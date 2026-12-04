# 피격과 재구성

투사체가 군체 보스를 관통하면 경로에 있던 구체가 즉시 사라집니다. 관통이 끝나면 보스 관리자는 살아남은 구체를 각 부위에 몇 개씩 배치할지 다시 계산합니다. 부족한 부위에 구체를 보내고, 각 구체에 새 목표 위치를 배정해 거인의 형상을 재구성합니다.

```mermaid
flowchart TD
    subgraph During[관통 중 · 투사체의 프레임별 처리]
        W[월드 Sweep으로 투사체 이동 끝점 결정] --> A{부위별 격자에서 명중한 구체가 있는가?}
        A -->|예| C[첫 피격이면 피해 구간 열기 · 맞은 구체 즉시 제거 및 재분배 예약]
        A -->|아니오| D
        C --> D{열린 피해 구간을 닫을 조건인가?}
        D -->|아니오 · 다음 프레임| W
    end
    D -->|예| E[피해 구간 닫기]
    subgraph After[관통 후 · 보스 관리자의 Tick]
        E --> F[모든 피해 구간이 닫히면 예약된 재분배 실행]
        F --> G[부위별 목표 개수 계산 → 필요한 만큼 구체 이전 → 구체마다 목표 좌표 배정]
        G --> H[이동이 끝날 때까지 매 프레임 위치 갱신]
    end
```

## 맞은 구체를 찾아 즉시 제거하기

발사할 때 플레이어 컨트롤러가 보스 참조를 투사체에 전달합니다. 투사체는 이 참조를 약한 참조로 보관합니다. 매 프레임 `SweepSingleByObjectType()`으로 벽이나 바닥 같은 월드 장애물을 확인하고, 장애물이 있으면 **처음 닿았을 때의 투사체 중심**으로 이동 선분을 자릅니다. 보스 참조가 무효여도 투사체는 계속 비행하고 월드 장애물에 닿으면 소멸합니다. [`ASwarmProjectile::Advance()`](../Source/SwarmBoss/Projectiles/SwarmProjectile.cpp#L60)

보스는 부위마다 충돌을 끈 `Instanced Static Mesh`(ISM) 컴포넌트 하나로 구체를 그립니다. 피격 조회에는 `FSwarmParticleStore`의 부위별 로컬 격자를 사용합니다. 각 구체의 `ParticleId`는 현재 중심이 속한 셀 하나에 들어가며, 기본 셀 크기는 기준 탄 반지름 15cm와 구체 반지름 10cm를 더한 값의 두 배인 50cm입니다. 구체가 셀을 넘거나 부위를 옮기면 등록을 갱신하고, 제거 시 셀에서 뺍니다. [`FSwarmParticleStore`](../Source/SwarmBoss/Swarm/SwarmParticleStore.cpp)

관리자는 이동 선분을 부위 로컬 좌표로 바꾸고, 탄 반지름과 구체의 월드 피격 반지름 10cm를 반영한 검색 범위를 부위의 현재 중심 경계 박스와 겹쳐 봅니다. 겹치는 셀에서 찾은 후보는 **현재 구체 중심과 이동 선분 사이의 월드 제곱거리**가 합산 반지름의 제곱 이하일 때 명중합니다. 구체가 기존 범위를 벗어나면 중심 경계가 확장되므로 원래 도형 밖이나 관절 틈에 나온 구체도 맞힐 수 있습니다. [`FindHitParticleIds()`](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L2049)

ISM에서 구체 A를 교환 삭제하면, 마지막 칸에 있던 구체 B가 A가 쓰던 칸을 채웁니다.

| 구체 | 원래 위치 (ISM 번호) | A 삭제 후 |
| --- | --- | --- |
| A | `2`번 칸 | 삭제됨 |
| B | `7`번 칸 (마지막) | `2`번 칸으로 이동 |

보스 관리자가 부위 ISM의 `RemoveInstance(2)`를 호출하면, ISM이 A를 삭제하고 B를 `2`번 칸으로 옮깁니다. B의 화면 위치는 그대로입니다. 호출이 성공하면 관리자는 중앙 저장소의 A를 비활성으로 표시하고, `InstanceToParticle[2]`가 B의 ID를 가리키게 하며, B의 `InstanceIndex`도 `2`로 갱신합니다.

같은 프레임에 A와 B가 모두 맞으면 격자 조회가 끝날 때 두 구체의 `ParticleId`가 모입니다. `RemoveHitParticles()`는 각 ID를 처리할 때 중앙 저장소에서 현재 소속과 인스턴스 번호를 읽습니다. 따라서 A를 지운 뒤 B의 인스턴스 번호가 `7`에서 `2`로 바뀌어도 B를 올바르게 삭제할 수 있습니다. [`RemoveHitParticles()`](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L1241)

## 관통이 끝날 때까지 손실 모으기

한 발이 보스를 통과하는 동안 여러 프레임에 걸쳐 구체가 사라질 수 있습니다. 투사체는 보스를 처음 맞힌 프레임에 `BeginDamageWindow()`를 호출합니다. 이때부터 보스 관리자는 손실을 즉시 반영하면서도 자동 재분배는 미룹니다. 구체를 제거할 때 자동 재분배가 켜져 있으면 `bRebalancePending`을 설정해 둡니다.

투사체가 **이번 프레임에 보스를 맞히지 않았고**, 프레임 끝의 투사체 중심이 **`GetSwarmBounds()`를 투사체 반지름만큼 확장한 상자 밖**에 있으면 `EndDamageWindow()`를 호출합니다. 이 상자는 부위의 도형 크기와 현재 월드 Transform으로 계산합니다. 따라서 팔과 몸통 사이의 틈에서 잠깐 피격이 끊겨도 상자 안에 있으면 기다립니다. 투사체가 벽에 닿거나 수명이 끝나 사라질 때도 열린 구간을 닫습니다. [`GetSwarmBounds()`](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L2026) · [`ASwarmProjectile::Advance()`](../Source/SwarmBoss/Projectiles/SwarmProjectile.cpp#L60)

관리자의 `Tick()`은 `bRebalancePending`이 설정되어 있고 `OpenDamageWindowCount`가 `0`이면 `RebalancePartsFromDefinition()`을 호출합니다. 여러 발이 연달아 맞아 피해 구간이 겹쳤다면 마지막 구간이 닫힌 뒤 한 번 처리합니다. 이 시점의 생존 수로 목표를 계산하므로, 관통 도중 새 손실이 생길 때마다 목표가 다시 바뀌는 일을 피합니다. [`ASwarmBossManager::Tick()`](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L1866)

## 부위 사이에서 몇 개를 옮길지 결정하기

`RebalancePartsFromDefinition()`은 각 부위에 남은 구체 수를 합산한 뒤, 초기 형상 생성과 같은 가중치로 부위별 목표 개수를 계산합니다. 각 몫의 소수점 아래를 버리고 남은 구체 수는 `RemainderPartId`로 지정한 부위에 더합니다. [`RebalancePartsFromDefinition()`](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L1757)

몸통과 팔만 있고 가중치가 2:1이라고 가정해 봅시다. 피격 전에는 몸통 60개, 팔 30개였습니다. 팔에서 9개가 사라지면 현재 개수는 몸통 60개, 팔 21개입니다. 전체 생존 수 81개를 2:1로 나눈 목표는 몸통 54개, 팔 27개이므로 몸통에서 팔로 6개를 보냅니다.

`FSwarmTransferPlanner`는 각 부위의 `현재 개수 − 목표 개수`를 부모·자식 연결을 따라 말단부터 합산합니다. 예를 들어 팔은 2개, 팔에 연결된 손은 4개가 부족하다면, 몸통과 팔 사이에는 합계 6개가 들어와야 하고 팔과 손 사이에는 그중 4개가 흘러야 합니다. 이 계산으로 관리자는 어느 부위에서 어느 부위로 몇 개를 보낼지 알 수 있습니다. [`FSwarmTransferPlanner::Plan()`](../Source/SwarmBoss/Boss/SwarmTransferPlanner.cpp#L12)

보스 관리자는 출발 부위에서 다음 부위와의 연결점에 가까운 구체부터 고릅니다. 거리는 구체의 현재 월드 위치와 두 부위 연결점의 중간 지점 사이에서 비교합니다. 예를 들어 몸통에서 손으로 구체를 보낼 때는 몸통 소속 구체 중 팔과 맞닿는 관절에 가까운 구체를 골라 손의 ISM으로 넘깁니다. 구체는 이후 손의 목표 좌표를 향해 움직입니다. [`RebalanceToCounts()`](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L1516)

## 각 구체가 어디로 갈지 정하기

목표 개수는 팔에 구체가 몇 개 필요한지 알려 줍니다. 그 구체들이 팔 안에서 차지할 자리와 각 자리로 갈 구체는 `RebalanceToCounts()`에서 다음 순서로 정합니다.

1. **목표 좌표 준비.** 개수나 구성원이 바뀌는 부위의 새 도형 크기와 목표 좌표를 구합니다. 먼저 최초 샘플링 결과를 재사용하고, 새 도형 안에서 필요한 개수를 확보할 수 없으면 다시 샘플링합니다. [군체 형상 생성](SwarmGeneration.md)
2. **부위 배치와 구체 이전 계획.** `CalculatePartPlacement()`가 새 도형 크기에 맞춰 각 부위의 최종 Transform을 계산합니다. 관리자는 관절에 가까운 구체를 골라 목적지를 정하고, 현재 월드 위치에서 이동을 이어가도록 계획용 복사본의 좌표를 최종 소속 부위 기준으로 바꿉니다. [배치 계획](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L471)
3. **목표 배정.** 기존 구체와 새로 들어올 구체를 함께 고려해 해당 부위의 목표 좌표와 일대일로 짝짓습니다. 개수와 구성원이 모두 그대로인 부위는 기존 목표를 유지합니다.
4. **계획 적용.** `UpdateParticleMovement()`가 부위 Transform을 적용하고, 소속이 바뀐 구체를 목적지 ISM으로 옮기며, 현재 위치와 목표를 중앙 저장소에 확정합니다. 셀 등록도 확정된 소속과 현재 좌표를 따릅니다. [위치 갱신](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L2132)

`FSwarmTargetAssigner`는 목표점 목록을 순회하면서 각 목표점에 가장 가까운 미배정 구체를 골라 즉시 배정합니다. 기존 구체의 시작점은 현재 위치입니다. 다른 부위에서 들어올 구체의 시작점이 도착 부위 밖에 있으면, 도착 부위 도형 안으로 보정한 위치를 배정에 사용합니다. [`FSwarmTargetAssigner::Assign()`](../Source/SwarmBoss/Swarm/SwarmTargetAssigner.cpp#L394)

목표점 순서대로 배정하다 보면, 마지막에 먼 구체만 남을 수 있습니다. 이때 여러 구체의 목표를 도미노처럼 하나씩 바꿔 긴 이동을 줄입니다. 아래는 한 부위의 목표 좌표를 한 축으로 단순화한 예시입니다. 목표를 `10`, `20`, `0` 순서로 배정하면 A가 `10`, B가 `20`을 받습니다. C도 `20` 근처에 있지만, 이제 빈 목표는 `0`뿐입니다.

| 구체 | 출발 위치 | 처음 받은 목표 (이동 거리) | 바꾼 목표 (이동 거리) |
| --- | ---: | --- | --- |
| A | `9` | `10` (1) | `0` (9) |
| B | `19` | `20` (1) | `10` (9) |
| C | `22` | `0` (**22**) | `20` (**2**) |

이 예시에서 이동 거리 기준을 `10`으로 두면, C에 B의 목표 `20`을 주고 B에 A의 목표 `10`을 준 뒤 A에 `0`을 줄 수 있습니다. 가장 긴 이동은 `22`에서 `9`로 줄어듭니다. 실제 구현은 기준을 넘는 배정을 잠시 풀고, 각 구체가 기준 거리 안에서 갈 수 있는 목표만 따라가며 빈 목표까지 이어지는 순서를 너비 우선 탐색으로 찾습니다. 탐색 한도 안에서 순서를 찾지 못하면 기존 배정을 유지합니다. 이동 중 구체들의 경로는 겹칠 수 있습니다. [`RepairLongMoves()`](../Source/SwarmBoss/Swarm/SwarmTargetAssigner.cpp#L211)

## 목표까지 이동시키기

목표 배정이 끝나면 보스 관리자는 매 프레임 `UpdateParticleMovement()`를 호출해 구체를 목표 위치에 조금씩 가까이 보냅니다. 다른 부위에서 몸통으로 넘어온 구체는 원래 있던 자리에서 몸통 안의 목표까지 움직입니다. 보간에 쓰는 현재 위치와 목표 위치는 모두 몸통의 ISM 기준 로컬 좌표입니다.

구체는 처음에 빠르게 움직이고, 목표에 가까워질수록 느려집니다. 이동 거리가 달라도 `ReconstructionDuration`이 지나면 각자 목표에 도착합니다. 구체가 어느 셀에 속하는지는 ISM 위치 쓰기가 성공한 뒤 확정한 현재 좌표로 갱신합니다. [`UpdateParticleMovement()`](../Source/SwarmBoss/Boss/SwarmBossManager.cpp#L2132)
