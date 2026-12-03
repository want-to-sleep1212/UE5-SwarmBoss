#include "SwarmParticleStore.h"

#include "Swarm/SwarmGridCoordinates.h"

// 구체 배열, 활성 수, 부위별 피격 셀과 중심 경계를 초기화한다.
// 구체 배열에 ExpectedParticleCount만큼 용량을 확보하고, 이후 사용할 로컬 셀 한 변(cm)을 정한다.
void FSwarmParticleStore::Reset(int32 ExpectedParticleCount, double InHitGridCellSize)
{
	check(FMath::IsFinite(InHitGridCellSize) && InHitGridCellSize > 0.0);

	Particles.Reset(ExpectedParticleCount);
	PartHitGrids.Reset();
	HitGridCellSize = InHitGridCellSize;
	ActiveParticleCount = 0;
}

// Reset()으로 셀 크기를 정한 뒤, LocalPositions의 좌표마다 FSwarmParticle을 배열 끝에 추가한다.
// 현재 위치와 목표 위치를 PartId 부위의 ISM 로컬 좌표로 기록하고, 현재 위치의 셀에 등록한 뒤 활성 수를 늘린다.
// 반환값은 첫 번째로 추가한 원소의 배열 인덱스이며, 이 인덱스를 ParticleId로 사용한다.
int32 FSwarmParticleStore::AddParticles(ESwarmPartId PartId, TConstArrayView<FVector> LocalPositions)
{
	const int32 FirstParticleId = Particles.AddDefaulted(LocalPositions.Num());

	for (int32 PointIndex = 0; PointIndex < LocalPositions.Num(); ++PointIndex)
	{
		const int32 ParticleId = FirstParticleId + PointIndex;
		FSwarmParticle& Particle = Particles[ParticleId];
		Particle.PartId = PartId;
		Particle.LocalPosition = LocalPositions[PointIndex];
		Particle.TargetLocalPosition = Particle.LocalPosition;

		RegisterParticleInHitGrid(ParticleId, Particle);
	}

	ActiveParticleCount += LocalPositions.Num();

	return FirstParticleId;
}

// Particles[ParticleId]가 살아 있고 좌표가 유효하면 TargetLocalPosition을 갱신한다.
// 목표는 소속 도형의 로컬 좌표다. MoveDuration은 도착까지의 초이며 0이면 기존 고정 속도 이동을 사용한다.
// 새 목표를 받으면 현재 위치 기준으로 남은 시간을 다시 설정한다. ID·좌표·시간이 잘못됐거나 비활성이면 false를 반환한다.
bool FSwarmParticleStore::AssignTarget(int32 ParticleId, const FVector& TargetLocalPosition, float MoveDuration)
{
	if (!Particles.IsValidIndex(ParticleId) || TargetLocalPosition.ContainsNaN()
		|| !FMath::IsFinite(MoveDuration) || MoveDuration < 0.0f)
	{
		return false;
	}

	FSwarmParticle& Particle = Particles[ParticleId];

	if (!Particle.bActive)
	{
		return false;
	}

	Particle.TargetLocalPosition = TargetLocalPosition;
	Particle.RemainingMoveTime = Particle.LocalPosition == TargetLocalPosition ? 0.0f : MoveDuration;

	return true;
}

// 활성 Particles[ParticleId]를 현재 부위의 셀에서 빼고, 배열에는 비활성 상태로 남겨 다른 ParticleId를 보존한다.
// InstanceIndex와 남은 이동 시간을 초기화하고 활성 수를 한 번만 줄인다. 부위의 중심 경계는 유지한다.
void FSwarmParticleStore::DeactivateParticle(int32 ParticleId)
{
	FSwarmParticle& Particle = Particles[ParticleId];

	if (!Particle.bActive)
	{
		return;
	}

	FSwarmPartHitGrid& Grid = PartHitGrids.FindChecked(Particle.PartId);
	RemoveParticleFromCell(Grid, SwarmGrid::ToCell(Particle.LocalPosition, HitGridCellSize), ParticleId);

	Particle.bActive = false;
	Particle.InstanceIndex = INDEX_NONE;
	Particle.RemainingMoveTime = 0.0f;
	--ActiveParticleCount;
}

// Manager가 양쪽 ISM의 소속 변경을 마친 뒤, 활성 ParticleId를 출발 부위의 셀에서 새 부위의 셀로 옮긴다.
// 소속과 목적지 인스턴스 번호를 갱신하며, 두 좌표는 새 부위 ISM 기준이다. 활성 수와 남은 이동 시간은 유지한다.
void FSwarmParticleStore::UpdateParticlePart(int32 ParticleId, ESwarmPartId PartId, int32 InstanceIndex,
	const FVector& LocalPosition, const FVector& TargetLocalPosition)
{
	check(Particles.IsValidIndex(ParticleId) && Particles[ParticleId].bActive);

	FSwarmParticle& Particle = Particles[ParticleId];
	FSwarmPartHitGrid& SourceGrid = PartHitGrids.FindChecked(Particle.PartId);
	RemoveParticleFromCell(SourceGrid, SwarmGrid::ToCell(Particle.LocalPosition, HitGridCellSize), ParticleId);

	Particle.PartId = PartId;
	Particle.InstanceIndex = InstanceIndex;
	Particle.LocalPosition = LocalPosition;
	Particle.TargetLocalPosition = TargetLocalPosition;

	RegisterParticleInHitGrid(ParticleId, Particle);
}

void FSwarmParticleStore::SetInstanceIndex(int32 ParticleId, int32 InstanceIndex)
{
	Particles[ParticleId].InstanceIndex = InstanceIndex;
}

// ISM 갱신에 성공한 활성 ParticleId의 현재 위치와 남은 이동 시간(초)을 기록한다.
// LocalPosition은 소속 ISM 로컬 좌표다. 셀이 바뀔 때만 ID를 옮기고 중심이 기존 경계를 벗어나면 해당 축을 확장한다.
void FSwarmParticleStore::UpdateMovementProgress(int32 ParticleId, const FVector& LocalPosition, float RemainingMoveTime)
{
	FSwarmParticle& Particle = Particles[ParticleId];

	if (Particle.LocalPosition != LocalPosition)
	{
		FSwarmPartHitGrid& Grid = PartHitGrids.FindChecked(Particle.PartId);
		const FIntVector PreviousCell = SwarmGrid::ToCell(Particle.LocalPosition, HitGridCellSize);
		const FIntVector NextCell = SwarmGrid::ToCell(LocalPosition, HitGridCellSize);

		if (PreviousCell != NextCell)
		{
			RemoveParticleFromCell(Grid, PreviousCell, ParticleId);
			Grid.Cells.FindOrAdd(NextCell).Add(ParticleId);
		}

		Grid.LocalCenterBounds += LocalPosition;
		Particle.LocalPosition = LocalPosition;
	}

	Particle.RemainingMoveTime = RemainingMoveTime;
}

// Particles의 활성 ParticleId를 소속 ISM 로컬 좌표인 Particle.LocalPosition의 셀에 등록한다.
// 부위의 첫 구체면 경계를 만들고, 이후에는 구체 중심을 포함하도록 경계를 확장한다.
void FSwarmParticleStore::RegisterParticleInHitGrid(int32 ParticleId, const FSwarmParticle& Particle)
{
	FSwarmPartHitGrid& Grid = PartHitGrids.FindOrAdd(Particle.PartId);
	const FIntVector Cell = SwarmGrid::ToCell(Particle.LocalPosition, HitGridCellSize);

	Grid.Cells.FindOrAdd(Cell).Add(ParticleId);
	Grid.LocalCenterBounds += Particle.LocalPosition;
}

// 지정 부위 Grid에서 정수 셀 좌표 Cell에 등록된 ParticleId 하나를 뺀다.
// 셀에 다른 구체가 없으면 셀을 지우고, 부위 중심 경계는 그대로 둔다.
void FSwarmParticleStore::RemoveParticleFromCell(FSwarmPartHitGrid& Grid, const FIntVector& Cell, int32 ParticleId)
{
	TArray<int32>& ParticleIds = Grid.Cells.FindChecked(Cell);
	const int32 RemovedCount = ParticleIds.RemoveSingleSwap(ParticleId, EAllowShrinking::No);
	check(RemovedCount == 1);

	if (ParticleIds.IsEmpty())
	{
		Grid.Cells.Remove(Cell);
	}
}
