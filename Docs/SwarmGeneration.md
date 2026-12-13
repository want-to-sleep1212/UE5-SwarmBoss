# 군체 형상 생성과 관절 제어

[프로젝트 개요](../README.md) · [초기 배분](#부위별-구체-수와-크기-정하기) · [샘플링](#도형-안에서-구체가-들어갈-자리-찾기) · [관절 제어](#관절-움직임과-재구성을-함께-적용하기) · [검증 코드](#형상과-자세의-검증)

## 시스템 구조

거인은 부위마다 하나의 Instanced Static Mesh(ISM) 컴포넌트를 갖습니다. 관리자는 팔을 회전할 때 컴포넌트의 Transform을 바꾸고, 구체가 팔 안에서 이동할 때는 해당 인스턴스의 로컬 좌표를 바꿉니다. 같은 구체를 피격 판정에서도 찾을 수 있도록 `ParticleId`로 소속 부위와 현재 인스턴스 번호를 추적합니다.

화살표는 데이터가 전달되는 방향을 나타냅니다. 형상 생성과 피격 후 재분배 모두 관리자가 계산 결과를 모아 적용합니다.

```mermaid
flowchart TD
    D["USwarmFormDefinition · 부위와 연결 규칙"] --> M["ASwarmBossManager"]
    A["USwarmBossAnimationComponent · 위치와 자세"] --> M
    P["ASwarmProjectile · 이동 선분과 반지름"] --> M
    M -->|부위별 목표 개수와 도형| S["FSwarmShapeSampler"]
    S -->|크기와 로컬 목표점| M
    M -->|부위 트리와 현재 및 목표 개수| T["FSwarmTransferPlanner"]
    T -->|이동 경로와 수량| M
    M -->|부위별 시작점과 목표점| G["FSwarmTargetAssigner"]
    G -->|구체별 목표 인덱스| M
    M -->|소속과 위치 갱신| R["FSwarmParticleStore · 구체 상태와 피격 격자"]
    M -->|자세와 인스턴스 위치 반영| I["부위별 ISM"]
```

| 시점 | 관리자가 처리하는 일 |
| --- | --- |
| 최초 생성 | 부위별 개수 계산 → 도형 안에 목표점 생성 → 부위 조립과 구체 등록 |
| 관통 중 | 이동 선분 주변의 구체 조회 → 맞은 ID를 저장소와 ISM에서 제거 |
| 관통 직후 | [이동 수량 결정](HitAndReconstruction.md#부위-사이에서-몇-개를-옮길지-결정하기) → 목표점 준비 → [부위별 병렬 배정](HitAndReconstruction.md#부위별로-병렬-계산할-수-있는-이유) → 첫 이동 반영 |
| 이후 프레임 | 진행 중인 자세와 구체 위치 갱신 → 현재 위치에 맞춰 피격 격자 갱신 |

## 기본 도형으로 부위 정의하기

`USwarmFormDefinition`은 거인을 구성할 부위의 설정을 담는 데이터 에셋입니다. 예를 들어 몸통을 넓은 박스, 팔을 세로로 긴 박스로 정의하고, 팔의 부모를 몸통으로 지정할 수 있습니다. 두 박스는 구체의 중심이 들어갈 영역입니다. 실제 화면에서는 각 영역 안에 배치한 구체들이 모여 부위의 모양을 이룹니다. [`USwarmFormDefinition`](../Source/SwarmBoss/Boss/SwarmFormDefinition.h)

| 부위 설정 | 정하는 것 |
| --- | --- |
| `Shape`, `BoxHalfExtentsRatio` | 구체 중심을 배치할 영역이 구형인지 박스형인지 정합니다. 박스의 경우 가로·세로·높이의 비율도 정합니다. |
| `AllocationWeight` | 전체 구체 중 이 부위에 배정할 비중을 정합니다. |
| `ParentPartId` | 이 부위가 어느 부위에 붙는지 정합니다. 몸통은 최상위 부위이고, 팔은 몸통에 붙습니다. |
| `ParentAnchor`, `ChildAnchor` | 부모와 자식에서 서로 맞출 위치를 정합니다. 팔이라면 몸통의 옆면과 팔의 위쪽에서 각각 연결점을 잡습니다. |

## 부위별 구체 수와 크기 정하기

[`GenerateInitialParts()`](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L1067)는 전체 구체 수 `InitialParticleCount`를 부위별로 나눕니다. [`GenerateTargets()`](../Source/SwarmBoss/Swarm/SwarmShapeSampler.cpp#L183)는 부위에 할당된 개수로 도형의 초기 크기를 계산합니다.

| 계산값 | 계산식 | 설계 의도 |
| --- | --- | --- |
| 부위별 개수 `N` | `floor(전체 개수 × 부위 가중치 / 가중치 합)` | 정수 배분 후 남은 구체를 `RemainderPartId`에 더해 총수 보존 |
| 최소 중심 간격 `d` | `2 × ParticleRadius + SpacingMargin` | 구체 반지름을 고정하면서 표면 사이의 여유 확보 |
| 초기 부피 `V` | `N × d³ / PackingCoefficient` | 같은 설정에서 구체 수에 비례하는 공간 확보 |

구형은 부피로 반지름을 구하고, 박스는 축별 반길이의 비율을 유지한 채 세 축을 같은 배율로 조정합니다. `PackingCoefficient`를 높이면 초기 부피가 줄어듭니다. 샘플링 도중 경계를 확장할 수 있으므로 실제 밀도는 부위마다 달라질 수 있습니다.

## 도형 안에서 구체가 들어갈 자리 찾기

규칙적인 격자에 구체를 놓으면 일정한 방향으로 줄이 생깁니다. 반대로 각 좌표를 독립적으로 무작위 추출하면 두 구체가 거의 같은 자리에 놓일 수 있습니다. **3D Poisson Disk Sampling**으로 후보는 무작위로 만들고, 이미 채택한 점과의 거리를 검사해 최소 간격을 확보합니다.

1. **후보 생성** — 도형 안의 첫 점에서 시작해 활성 목록의 점 주변에 후보를 만듭니다. 반경은 `d × ∛(1 + 7u)`입니다. 균등 난수 `u`를 반경의 세제곱에 적용해 반경 `d`부터 `2d` 사이의 구각 부피에 고르게 분포시킵니다. [후보 생성 코드](../Source/SwarmBoss/Swarm/SwarmShapeSampler.cpp#L73)
2. **경계와 간격 검사** — 도형 밖의 후보를 버립니다. 격자 한 변의 길이가 `d`이므로 어느 한 축이라도 셀 인덱스 차이가 2 이상이면 두 점은 최소 `d`만큼 떨어져 있습니다. 현재 셀과 인접 셀을 합쳐 최대 27개 셀의 점만 검사합니다. 한 셀에 여러 점이 있을 수 있어 셀마다 점 인덱스 배열을 둡니다. [격자 조회](../Source/SwarmBoss/Swarm/SwarmShapeSampler.cpp#L80)
3. **활성 목록 갱신** — 통과한 점은 격자와 활성 목록에 추가합니다. 정해진 횟수만큼 시도해도 후보를 채택하지 못한 점은 활성 목록에서 제거합니다.

목표 개수에 도달하자마자 멈추면 구체가 시작점 주변에 몰릴 수 있습니다. 그래서 더 시도할 점이 없어질 때까지 탐색한 뒤, 채택된 점 중 필요한 수만큼 무작위로 고릅니다. 점이 부족하면 최소 간격을 유지하면서 도형을 넓혀 다시 시도합니다. 허용된 확장 범위에서 목표 개수를 채우지 못하거나 후보 검사 횟수 한도에 걸리면 샘플링은 실패합니다. 초기 생성에서는 모든 부위의 샘플링이 성공한 뒤 구체를 만듭니다.

최소 간격을 검사하는 범위는 **한 부위 안의 목표 좌표 사이**입니다. 부위마다 별도의 격자를 만들어 검사하므로, 서로 다른 부위의 구체 사이 거리나 재구성 도중의 이동은 이 검사의 범위 밖입니다.

## 연결점에 맞춰 거인 조립하기

[`AddPartParticles()`](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L1453)는 도형 중심 기준의 로컬 좌표마다 부위 ISM에 인스턴스를 하나씩 만들고, 저장소에 `ParticleId`와 해당 부위의 인스턴스 번호를 기록합니다.

팔의 ISM은 몸통의 ISM에 붙습니다. `ApplyPartPlacement()`는 두 부위의 현재 크기에 맞춰 연결점의 로컬 좌표를 구하고, 몸통 쪽 연결점 바깥에 팔 쪽 연결점을 맞춥니다. 이때 바깥으로 띄우는 거리는 `Gap + 두 부위의 구체 반지름`입니다. 도형 경계는 구체 중심이 들어갈 수 있는 한계이므로, 경계에 놓인 구체의 표면은 반지름만큼 바깥에 있기 때문입니다. `Gap`은 이렇게 구체 반지름까지 고려하고 남겨 둘 여유를 정합니다. [`ApplyPartPlacement()`](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L909)

연결점은 각 축의 반길이에 대한 비율로 저장합니다. 몸통 폭이 줄면 같은 비율로 새 옆면의 위치를 구할 수 있습니다. [기본 자세의 최저점](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L637)은 도형 경계와 구체 반지름으로 계산해 관리자 루트 높이에 맞춥니다. 실제 지형 높이는 조회하지 않습니다.

## 관절 움직임과 재구성을 함께 적용하기

**연결점은 기본 자세에서 팔을 붙일 위치를 정하고, 피벗은 팔이 회전할 중심을 정합니다.** 아래는 팔을 박스로 단순화해 정면에서 본 예입니다. 몸통 쪽 모서리 A를 연결점으로 쓰더라도 팔을 들어 올릴 때는 윗면 중앙 J를 고정합니다.

![기본 자세와 팔을 90도 들어 올린 자세 비교. 팔의 연결점 A와 중심 P는 고정된 피벗 J 주위를 회전합니다.](../Media/joint-pivot.svg)

이 예에서 팔의 로컬 연결점 비율 `ChildAnchor`는 `(0, −1, 1)`입니다. [`GetPivotPoint()`](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L468)는 X와 Y를 0으로 두고 Z만 유지해 피벗 비율 `(0, 0, 1)`을 얻습니다. 팔이 짧아져도 새 반길이에 이 비율을 적용하면 피벗이 윗면 중앙에 남습니다.

부모 로컬 공간에서 관절을 `J`, 기본 팔 중심을 `P₀`, 자세 회전을 `Q`라 하면 새 중심은 `P = J + Q(P₀ − J)`입니다. 관절에서 팔 중심까지의 벡터를 회전시키므로 관절은 제자리에 남습니다. 팔의 방향에도 같은 회전을 적용합니다. [상대 Transform 계산](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L476)

### 거인의 크기에 맞춰 착지점 정하기

팔 길이가 달라지면 같은 위치에 착지해도 손이 닿는 곳이 달라집니다. [`CalculateJumpLandingLocation()`](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L786)은 도약 전에 현재 부위 크기와 착지 자세를 조합해 양손 중심의 중점을 예측합니다. 목표의 월드 XY에서 이 중점의 수평 오프셋을 빼 액터의 착지 위치를 정합니다. 평지를 가정해 착지 Z는 출발 높이로 유지합니다.

[`StartJumpAttack()`](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L973)에서 플레이어 위치를 읽어 착지점을 한 번 정합니다. 비행 중 플레이어가 움직이거나 피격으로 팔 길이가 바뀌면 실제 착지 시 양손의 중점은 플레이어 위치와 달라질 수 있습니다.

### 자세 변경과 재분배가 겹치는 프레임

점프 공격에서 [`USwarmBossAnimationComponent::AdvanceJumpAttack()`](../Source/SwarmBoss/Boss/SwarmBossAnimationComponent.cpp#L83)은 시간에 따른 액터 위치와 상체·양팔의 자세를 계산합니다. [관리자의 `Tick()`](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L2317)은 이 자세를 먼저 적용한 뒤 재분배와 이동을 처리합니다. 팔이 회전하면 팔 ISM의 로컬 좌표를 그대로 둔 구체도 함께 회전합니다.

재분배로 팔의 크기나 연결 위치가 바뀌면 [`PrepareRebalanceParticles()`](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L841)는 변경 직전의 월드 위치를 새 부위 Transform 기준의 로컬 위치로 환산합니다. 여기서 [새 목표까지 보간](HitAndReconstruction.md#목표까지-이동시키기)하면 관절을 따라 움직이는 동안에도 부위 안에서 재구성을 이어갈 수 있습니다.

## 피격 후에는 어떤 점을 다시 쓸 수 있나?

도형을 줄일 때 모든 좌표에 같은 축소율을 곱하면 구체 사이의 거리도 줄어듭니다. 반지름은 고정이므로 처음에 최소 간격을 겨우 만족했던 두 구체가 겹칠 수 있습니다. 그래서 **경계만 줄이고 그 안에 남은 점의 좌표는 유지**합니다.

초기 생성에서 `GenerateTargets()`에 `bKeepUnusedPoints=true`를 넘깁니다. 부위별 `InitialTargets`에는 실제 사용한 `Points`와 같은 샘플링에서 얻은 여분의 `UnusedPoints`가 함께 남습니다. 두 목록은 한 번의 간격 검사를 공유하므로 섞어 골라도 최소 간격이 유지됩니다.

1. `RebalanceToCounts()`는 현재 개수와 목표 개수가 같고 구체를 주고받지 않는 부위를 건너뜁니다. 이때는 기존 목표가 유지됩니다.
2. 다시 배정할 부위의 목표 개수가 **최초 개수**와 같으면 최초 좌표와 크기를 복사합니다. 그 외에는 최초 반길이에서 샘플링 때의 확장분을 제거하고 `∛(목표 개수 / 최초 개수)`를 곱합니다. 예를 들어 800개에서 100개로 줄면 각 축의 기본 반길이는 절반이 됩니다.
3. 새 경계에 들어오는 점을 `Points`부터 고르고 모자라면 `UnusedPoints`에서 보충합니다. 최초 범위를 벗어나거나 점이 부족하면 해당 부위만 다시 샘플링합니다. 최초 개수와 다른 0개·1개 요청은 샘플러가 각각 빈 목록과 원점 하나를 반환합니다.

좌표를 재사용해도 이를 차지할 구체는 [현재 구성원과 유입 구체를 함께 배정](HitAndReconstruction.md#각-구체가-어디로-갈지-정하기)해 결정합니다. [재사용 조건](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L353) · [재샘플링 분기](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L1919) · [비용 비교](Profiling.md#3-최초-샘플링-결과-재사용)

## 형상과 자세의 검증

생성 경로는 국소 격자 검사만 수행합니다. [`ValidateTargets()`](../Source/SwarmBoss/Swarm/SwarmShapeSampler.cpp#L151)는 모든 점 쌍을 직접 비교하는 독립 검증 경로입니다. 이 검사는 `O(N²)` 비용이 들기 때문에 테스트와 프리뷰 진단에서 사용합니다.

| 자동화 테스트 | 확인하는 조건 |
| --- | --- |
| [SamplingInvariants](../Source/SwarmBoss/Swarm/SwarmShapeSamplerTests.cpp#L113) | 구·박스와 여러 시드에서 목표 개수, 경계, 최소 간격과 확장 한도 |
| [InitialTargetReuse](../Source/SwarmBoss/Swarm/SwarmShapeSamplerTests.cpp#L2709) | 팔을 최초 개수로 복원하면 유입 구체까지 포함한 목표가 중복 없이 최초 좌표 집합과 일치 |
| [JointPose](../Source/SwarmBoss/Swarm/SwarmShapeSamplerTests.cpp#L2975) · [LandingTarget](../Source/SwarmBoss/Swarm/SwarmShapeSamplerTests.cpp#L3348) | 관절 회전과 착지 자세에서의 위치 계산 |
