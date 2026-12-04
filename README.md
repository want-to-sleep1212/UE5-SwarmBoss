# 군체 보스

Unreal Engine 5.7과 C++로 개발 중인 군체 보스 기술 데모입니다. 개별 구체들이 모여 거인 하나를 이룹니다. 투사체가 군체를 관통하면 경로에 있던 구체들이 사라집니다. 남은 구체들은 부위 사이를 이동해 빈자리를 채우고, 거인은 원래의 비율을 유지하며 작아집니다.

향후에는 거인을 구성하는 구체들이 재배치되어 여러 자루의 검으로 변하는 기능을 추가할 계획입니다.

## 시연

![투사체 피격 후 군체 재구성](Media/swarm-hit-reconstruction.gif)

[시연 영상](https://youtu.be/WgvwN_u2ToU)

## 개발 환경 및 기술

| 구분 | 사용 기술 |
| --- | --- |
| 엔진·언어 | Unreal Engine 5.7, C++ |
| 렌더링 | Instanced Static Mesh (ISM) |
| 형상 정의 | Data Asset |
| 구체 배치 | 3D Poisson Disk Sampling |

## 핵심 시스템

### [군체 형상 생성](Docs/SwarmGeneration.md)

구체를 부위별 가중치에 따라 나누고, 각 도형 안에 최소 간격을 지켜 배치한 뒤 연결점에 맞춰 거인을 조립합니다.

### [피격과 재구성](Docs/HitAndReconstruction.md)

투사체의 이동 경로를 부위별 공간 격자에서 조회해 맞은 구체를 즉시 제거합니다. 한 발의 관통이 끝나면 관절 가까이의 구체를 부족한 부위로 보내고, 남은 구체를 새 목표 위치에 배정합니다.

### [프로파일링](Docs/Profiling.md)

Unreal Insights로 재분배 비용을 분석해 초기 목표점을 재사용하고, 목표 배정과 도미노 탐색을 개선했습니다. 군체 구체의 Chaos 충돌을 끄고 피격을 격자 조회로 전환해 ISM 위치 갱신에서 충돌 바디 동기화 비용을 없앴습니다.

초기와 최근 에디터 플레이 기록에서 재분배에 가장 오래 걸린 프레임을 각각 골라 비교했습니다. 재분배 시간은 **66.07ms → 4.73ms**로 약 **93%** 줄었고, 같은 프레임의 게임 스레드 전체 시간은 **80.52ms → 13.90ms**로 약 **83%** 줄었습니다.

## 대표 소스 위치

| 영역 | 주요 소스 |
| --- | --- |
| 피격 처리 | [SwarmProjectile.cpp](Source/SwarmBoss/Projectiles/SwarmProjectile.cpp), [SwarmParticleStore.cpp](Source/SwarmBoss/Swarm/SwarmParticleStore.cpp) |
| 재구성 및 목표 배정 | [SwarmBossManager.cpp](Source/SwarmBoss/Boss/SwarmBossManager.cpp), [SwarmTransferPlanner.cpp](Source/SwarmBoss/Boss/SwarmTransferPlanner.cpp), [SwarmTargetAssigner.cpp](Source/SwarmBoss/Swarm/SwarmTargetAssigner.cpp) |
| 형상 정의와 배치 | [SwarmFormDefinition.h](Source/SwarmBoss/Boss/SwarmFormDefinition.h), [SwarmShapeSampler.cpp](Source/SwarmBoss/Swarm/SwarmShapeSampler.cpp) |
