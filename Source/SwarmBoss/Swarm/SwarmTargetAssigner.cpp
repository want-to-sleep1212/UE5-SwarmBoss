#include "Swarm/SwarmTargetAssigner.h"

#include "Swarm/SwarmGridCoordinates.h"
#include "HAL/PlatformTime.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

// 조회 준비부터 Found 임시 배열 해제까지의 워커 경과 사이클 합계를 반환한다.
uint64 FSwarmFindWithinStats::GetTotalCycles() const
{
	return SetupCycles + ScanCycles + SortCycles + StoreCycles + ReleaseCycles;
}

// 다른 부위의 누적 시간과 횟수를 더하고 호출당 후보 최댓값은 더 큰 쪽을 보존한다.
void FSwarmFindWithinStats::Accumulate(const FSwarmFindWithinStats& Other)
{
	SetupCycles += Other.SetupCycles;
	ScanCycles += Other.ScanCycles;
	SortCycles += Other.SortCycles;
	StoreCycles += Other.StoreCycles;
	ReleaseCycles += Other.ReleaseCycles;
	Calls += Other.Calls;
	VisitedCells += Other.VisitedCells;
	OccupiedCells += Other.OccupiedCells;
	DistanceChecks += Other.DistanceChecks;
	FoundCandidates += Other.FoundCandidates;
	MaxCandidates = FMath::Max(MaxCandidates, Other.MaxCandidates);
	FoundArrayGrowths += Other.FoundArrayGrowths;
	OutArrayGrowths += Other.OutArrayGrowths;
	ReachableCalls += Other.ReachableCalls;
	ExaminedCandidates += Other.ExaminedCandidates;
	OwnTargetSkips += Other.OwnTargetSkips;
	VisitedSkips += Other.VisitedSkips;
	DirectionSkips += Other.DirectionSkips;
	CostSkips += Other.CostSkips;
	QueuedOwners += Other.QueuedOwners;
	GoalEdges += Other.GoalEdges;
}

namespace
{
	// 부위 로컬 좌표의 구체 시작점 또는 목표점을 격자에 담는다.
	class FPointGrid
	{
	public:
		// InPoints의 인덱스를 CellSize 간격의 격자에 넣고 점이 들어 있는 칸의 범위를 기록한다.
		FPointGrid(TConstArrayView<FVector> InPoints, double InCellSize)
			: Points(InPoints)
			, CellSize(InCellSize)
			, RemainingPoints(InPoints.Num())
		{
			MinCell = FIntVector(MAX_int32);
			MaxCell = FIntVector(MIN_int32);

			for (int32 Index = 0; Index < Points.Num(); ++Index)
			{
				const FIntVector Cell = SwarmGrid::ToCell(Points[Index], CellSize);
				Cells.FindOrAdd(Cell).Add(Index);
				MinCell = FIntVector(FMath::Min(MinCell.X, Cell.X), FMath::Min(MinCell.Y, Cell.Y), FMath::Min(MinCell.Z, Cell.Z));
				MaxCell = FIntVector(FMath::Max(MaxCell.X, Cell.X), FMath::Max(MaxCell.Y, Cell.Y), FMath::Max(MaxCell.Z, Cell.Z));
			}
		}

		// 미배정 구체가 남아 있을 때 호출한다. 부위 로컬 목표 Point에서 가장 가까운 시작점 인덱스를 반환하고 격자에서 제거한다.
		// 같은 거리에서는 인덱스가 작은 구체를 고르며, 마지막으로 방문한 겹과 직접 비교 여부를 Stats에 기록한다.
		int32 TakeNearest(const FVector& Point, FSwarmAssignStats& Stats)
		{
			const FIntVector Center = SwarmGrid::ToCell(Point, CellSize);
			int32 BestIndex = INDEX_NONE;
			double BestDistSquared = TNumericLimits<double>::Max();

			const auto ConsiderPoints = [&](const TArray<int32>& Indices)
			{
				for (int32 Index : Indices)
				{
					const double DistSquared = FVector::DistSquared(Point, Points[Index]);
					if (DistSquared < BestDistSquared || (DistSquared == BestDistSquared && Index < BestIndex))
					{
						BestIndex = Index;
						BestDistSquared = DistSquared;
					}
				}
			};

			// Lo와 Hi 사이의 칸은 모두 이번에 추가된 바깥면에 속한다.
			const auto VisitFace = [&](const FIntVector& Lo, const FIntVector& Hi)
			{
				for (int32 X = Lo.X; X <= Hi.X; ++X)
				{
					for (int32 Y = Lo.Y; Y <= Hi.Y; ++Y)
					{
						for (int32 Z = Lo.Z; Z <= Hi.Z; ++Z)
						{
							if (const TArray<int32>* CellPoints = Cells.Find(FIntVector(X, Y, Z)))
							{
								ConsiderPoints(*CellPoints);
							}
						}
					}
				}
			};

			int32 Ring = 0;
			for (;; ++Ring)
			{
				const FIntVector RingMin = Center - FIntVector(Ring);
				const FIntVector RingMax = Center + FIntVector(Ring);
				FIntVector Lo(FMath::Max(RingMin.X, MinCell.X), FMath::Max(RingMin.Y, MinCell.Y), FMath::Max(RingMin.Z, MinCell.Z));
				FIntVector Hi(FMath::Min(RingMax.X, MaxCell.X), FMath::Min(RingMax.Y, MaxCell.Y), FMath::Min(RingMax.Z, MaxCell.Z));

				if (Lo.X <= Hi.X && Lo.Y <= Hi.Y && Lo.Z <= Hi.Z)
				{
					for (int32 Axis = 0; Axis < 3; ++Axis)
					{
						// 지나간 면을 범위에서 빼서 다음 축에서 모서리와 꼭짓점을 다시 순회하지 않는다.
						if (Lo[Axis] == RingMin[Axis])
						{
							FIntVector FaceHi = Hi;
							FaceHi[Axis] = Lo[Axis];
							VisitFace(Lo, FaceHi);
							++Lo[Axis];
						}
						if (Hi[Axis] == RingMax[Axis] && Lo[Axis] <= Hi[Axis])
						{
							FIntVector FaceLo = Lo;
							FaceLo[Axis] = Hi[Axis];
							VisitFace(FaceLo, Hi);
							--Hi[Axis];
						}
						if (Lo[Axis] > Hi[Axis])
						{
							break;
						}
					}
				}

				const bool bCoversGrid = RingMin.X <= MinCell.X && RingMin.Y <= MinCell.Y && RingMin.Z <= MinCell.Z
					&& RingMax.X >= MaxCell.X && RingMax.Y >= MaxCell.Y && RingMax.Z >= MaxCell.Z;

				// 현재 탐색 범위의 가장 가까운 면까지의 거리가 바깥 후보 거리의 하한이다.
				const FVector BoundsMin = FVector(RingMin) * CellSize;
				const FVector BoundsMax = (FVector(RingMax) + FVector(1.0)) * CellSize;
				const double DistanceToOutside = FMath::Min(
					(Point - BoundsMin).GetMin(), (BoundsMax - Point).GetMin());
				if (bCoversGrid || BestDistSquared == 0.0 || (BestIndex != INDEX_NONE && DistanceToOutside > 0.0 &&
					BestDistSquared < FMath::Square(DistanceToOutside)))
				{
					break;
				}

				// 다음 겹의 칸 수가 남은 구체 수 이상이면 남은 시작점을 직접 비교한다.
				if (24 * FMath::Square(static_cast<int64>(Ring) + 1) + 2 >= RemainingPoints)
				{
					for (const auto& Cell : Cells)
					{
						ConsiderPoints(Cell.Value);
					}
					++Stats.DirectScans;
					break;
				}
			}

			++Stats.SearchRingCounts[FMath::Min(Ring, 3)];
			Stats.MaxSearchRing = FMath::Max(Stats.MaxSearchRing, Ring);

			const FIntVector BestCell = SwarmGrid::ToCell(Points[BestIndex], CellSize);
			TArray<int32>& CellPoints = Cells.FindChecked(BestCell);
			CellPoints.RemoveSingleSwap(BestIndex, EAllowShrinking::No);
			if (CellPoints.IsEmpty())
			{
				Cells.Remove(BestCell);
			}
			--RemainingPoints;
			return BestIndex;
		}

		// 도미노용 목표 격자에서 부위 로컬 시작점 Point와 Radius 이내인 목표의 인덱스를 Out에 담는다.
		// 기존 Out은 비우고 가까운 순서로 기록한다. 같은 거리에서는 목표 인덱스가 작은 쪽이 먼저다.
		// 기존 수집·정렬 시간에 더해, bProfile이면 Profile에 조회 단계별 시간과 셀·후보·배열 증가 횟수를 기록한다.
		// 셀 조회와 거리 검사, 후보 추가는 한 구간에서 측정하고 Found 소멸 직후까지 전체 시간에 포함한다.
		template <bool bProfile>
		void FindWithin(const FVector& Point, double Radius, TArray<int32>& Out,
			uint64& CollectCycles, uint64& SortAndStoreCycles, FSwarmFindWithinStats* Profile) const
		{
			const uint64 CollectStart = FPlatformTime::Cycles64();
			uint64 SetupEnd = 0;
			uint64 SortStart;
			uint64 SortEnd = 0;
			uint64 StoreEnd;
			{
				Out.Reset();
				const FIntVector Lo = SwarmGrid::ToCell(Point - FVector(Radius), CellSize);
				const FIntVector Hi = SwarmGrid::ToCell(Point + FVector(Radius), CellSize);
				const double RadiusSquared = Radius * Radius;
				TArray<TPair<double, int32>> Found;
				if constexpr (bProfile)
				{
					SetupEnd = FPlatformTime::Cycles64();
				}

				for (int32 X = FMath::Max(Lo.X, MinCell.X); X <= FMath::Min(Hi.X, MaxCell.X); ++X)
				{
					for (int32 Y = FMath::Max(Lo.Y, MinCell.Y); Y <= FMath::Min(Hi.Y, MaxCell.Y); ++Y)
					{
						for (int32 Z = FMath::Max(Lo.Z, MinCell.Z); Z <= FMath::Min(Hi.Z, MaxCell.Z); ++Z)
						{
							if constexpr (bProfile)
							{
								++Profile->VisitedCells;
							}
							if (const TArray<int32>* CellTargets = Cells.Find(FIntVector(X, Y, Z)))
							{
								if constexpr (bProfile)
								{
									++Profile->OccupiedCells;
									Profile->DistanceChecks += CellTargets->Num();
								}
								for (int32 Target : *CellTargets)
								{
									const double DistSquared = FVector::DistSquared(Point, Points[Target]);
									if (DistSquared <= RadiusSquared)
									{
										if constexpr (bProfile)
										{
											Profile->FoundArrayGrowths += Found.Num() == Found.Max() ? 1 : 0;
										}
										Found.Emplace(DistSquared, Target);
									}
								}
							}
						}
					}
				}
				if constexpr (bProfile)
				{
					Profile->FoundCandidates += Found.Num();
					Profile->MaxCandidates = FMath::Max(Profile->MaxCandidates, Found.Num());
				}
				SortStart = FPlatformTime::Cycles64();
				Found.Sort([](const TPair<double, int32>& A, const TPair<double, int32>& B)
				{
					return A.Key != B.Key ? A.Key < B.Key : A.Value < B.Value;
				});
				if constexpr (bProfile)
				{
					SortEnd = FPlatformTime::Cycles64();
				}
				for (const TPair<double, int32>& Pair : Found)
				{
					if constexpr (bProfile)
					{
						Profile->OutArrayGrowths += Out.Num() == Out.Max() ? 1 : 0;
					}
					Out.Add(Pair.Value);
				}
				StoreEnd = FPlatformTime::Cycles64();
			}

			if constexpr (bProfile)
			{
				const uint64 ReleaseEnd = FPlatformTime::Cycles64();
				Profile->SetupCycles += SetupEnd - CollectStart;
				Profile->ScanCycles += SortStart - SetupEnd;
				Profile->SortCycles += SortEnd - SortStart;
				Profile->StoreCycles += StoreEnd - SortEnd;
				Profile->ReleaseCycles += ReleaseEnd - StoreEnd;
				++Profile->Calls;
			}
			SortAndStoreCycles += StoreEnd - SortStart;
			CollectCycles += SortStart - CollectStart;
		}

	private:
		TConstArrayView<FVector> Points;
		double CellSize;
		int32 RemainingPoints;
		TMap<FIntVector, TArray<int32>> Cells;
		FIntVector MinCell;
		FIntVector MaxCell;
	};

	enum class EDominoDirectionLimit : uint8
	{
		SixtyDegrees,
		NinetyDegrees,
		Unrestricted,
	};

	constexpr EDominoDirectionLimit DominoDirectionLimits[] = {
		EDominoDirectionLimit::SixtyDegrees,
		EDominoDirectionLimit::NinetyDegrees,
		EDominoDirectionLimit::Unrestricted,
	};

	struct FDominoDirectionFilter
	{
		// 부위 로컬 좌표 Start의 구체에서 빈 목표 Goal로 향하는 방향을 이 구체의 후보 검사에 재사용한다.
		FDominoDirectionFilter(EDominoDirectionLimit InLimit, const FVector& InStart, const FVector& Goal)
			: Limit(InLimit)
			, Start(InStart)
			, ToGoal(Limit == EDominoDirectionLimit::Unrestricted ? FVector::ZeroVector : Goal - Start)
			, GoalLengthSquared(Limit == EDominoDirectionLimit::SixtyDegrees ? ToGoal.SizeSquared() : 0.0)
		{
		}

		// 현재 구체에서 부위 로컬 좌표 NextStart의 소유 구체로 향하는 방향이 이번 탐색의 허용 각도에 드는지 반환한다.
		bool Allows(const FVector& NextStart) const
		{
			if (Limit == EDominoDirectionLimit::Unrestricted)
			{
				return true;
			}

			const FVector ToNext = NextStart - Start;
			const double Dot = FVector::DotProduct(ToNext, ToGoal);
			// 60도 조건은 정규화 대신 내적과 길이의 제곱으로 비교한다. 길이가 0인 연결도 통과한다.
			return Dot >= 0.0 && (Limit != EDominoDirectionLimit::SixtyDegrees
				|| FMath::Square(Dot) >= 0.25 * ToNext.SizeSquared() * GoalLengthSquared);
		}

		EDominoDirectionLimit Limit;
		const FVector& Start;
		FVector ToGoal;
		double GoalLengthSquared;
	};

	struct FProjectionSearchScratch
	{
		struct FEntry
		{
			int32 Node;
			double Cost;
			double Priority;
		};

		TArray<FEntry> Heap;
		TArray<int32> CostStamps;
		TArray<int32> ClosedStamps;
		TArray<double> Costs;
		uint64 HeapCycles = 0;
	};

	// 임시 배정 해제로 비운 목표 Goal까지, 구체 First에서 이어지는 교환 사슬을 찾는다.
	// Starts와 Targets는 부위 로컬 좌표다. Assigned와 Owner는 서로 역관계인 구체↔목표 인덱스 배열이다.
	// 그리디는 DirectionLimit를 통과한 소유 구체를 고정 사영축의 진척도 순으로 확장하고 빈 목표에 닿으면 성공한다.
	// A*는 실제 이동 비용을 누적하고 종료 노드가 힙에서 선택되면 성공한다. bApplyDirection이면 각도 검사부터 한다.
	// 성공 시 Via[목표 인덱스]를 따라 해당 목표로 이동할 구체를 복원할 수 있다. 기존 배정은 변경하지 않는다.
	// bProfile이면 검사한 목표와 각 제외·등록 결과를 Profile에 누적한다.
	template <bool bUseCosts, bool bApplyDirection, bool bProfile, typename FGetReachable>
	bool SearchProjection(TConstArrayView<FVector> Starts, TConstArrayView<FVector> Targets,
		TConstArrayView<int32> Assigned, TConstArrayView<int32> Owner, int32 First, int32 Goal,
		const FSwarmAssignSettings& Settings, int32 SearchStamp, TArray<int32>& VisitStamp, TArray<int32>& Via,
		EDominoDirectionLimit DirectionLimit, FProjectionSearchScratch& Scratch, FSwarmDominoPassStats& Stats,
		const FGetReachable& GetReachable, FSwarmFindWithinStats* Profile)
	{
		using FEntry = FProjectionSearchScratch::FEntry;
		const int32 Terminal = Starts.Num();
		const FVector& Origin = Starts[First];
		const FVector& GoalPosition = Targets[Goal];
		const FVector Axis = (GoalPosition - Origin).GetSafeNormal();
		const auto IsEarlier = [](const FEntry& A, const FEntry& B)
		{
			return A.Priority != B.Priority ? A.Priority < B.Priority : A.Node < B.Node;
		};

		Scratch.Heap.Reset();
		const auto Push = [&](const FEntry& Entry)
		{
#if WITH_DEV_AUTOMATION_TESTS
			const uint64 StartCycles = Settings.bMeasureDominoHeap ? FPlatformTime::Cycles64() : 0;
#endif
			Scratch.Heap.HeapPush(Entry, IsEarlier);
#if WITH_DEV_AUTOMATION_TESTS
			if (Settings.bMeasureDominoHeap)
			{
				Scratch.HeapCycles += FPlatformTime::Cycles64() - StartCycles;
			}
#endif
		};

		if constexpr (bUseCosts)
		{
			Scratch.CostStamps[First] = SearchStamp;
			Scratch.Costs[First] = 0.0;
		}
		Push({First, 0.0, bUseCosts ? FVector::Dist(Origin, GoalPosition) : 0.0});
		int32 Expanded = 0;

		while (!Scratch.Heap.IsEmpty())
		{
			FEntry Entry;
#if WITH_DEV_AUTOMATION_TESTS
			const uint64 StartCycles = Settings.bMeasureDominoHeap ? FPlatformTime::Cycles64() : 0;
#endif
			Scratch.Heap.HeapPop(Entry, IsEarlier, EAllowShrinking::No);
#if WITH_DEV_AUTOMATION_TESTS
			if (Settings.bMeasureDominoHeap)
			{
				Scratch.HeapCycles += FPlatformTime::Cycles64() - StartCycles;
			}
#endif

			const int32 Particle = Entry.Node;
			if constexpr (bUseCosts)
			{
				if (Entry.Cost != Scratch.Costs[Particle])
				{
					continue;
				}
				if (Particle == Terminal)
				{
					return true;
				}
				if (Scratch.ClosedStamps[Particle] == SearchStamp)
				{
					continue;
				}
			}

			if (Expanded >= Settings.MaxSearchNodes)
			{
#if WITH_DEV_AUTOMATION_TESTS
				++Stats.NodeLimitHits;
#endif
				return false;
			}
			++Expanded;
			++Stats.Expanded;
			const FDominoDirectionFilter DirectionFilter(DirectionLimit, Starts[Particle], GoalPosition);
			if constexpr (bUseCosts)
			{
				Scratch.ClosedStamps[Particle] = SearchStamp;
			}

			for (int32 Target : GetReachable(Particle, Stats))
			{
				if constexpr (bProfile)
				{
					++Profile->ExaminedCandidates;
				}
				if (Target == Assigned[Particle])
				{
					if constexpr (bProfile)
					{
						++Profile->OwnTargetSkips;
					}
					continue;
				}
				const int32 Next = Owner[Target];
				if constexpr (bUseCosts)
				{
					if (Next != INDEX_NONE && Scratch.ClosedStamps[Next] == SearchStamp)
					{
						if constexpr (bProfile)
						{
							++Profile->VisitedSkips;
						}
						continue;
					}
					if constexpr (bApplyDirection)
					{
						if (Next != INDEX_NONE && !DirectionFilter.Allows(Starts[Next]))
						{
							if constexpr (bProfile)
							{
								++Profile->DirectionSkips;
							}
							continue;
						}
					}

					const int32 Node = Next == INDEX_NONE ? Terminal : Next;
					const double NewCost = Entry.Cost + FVector::Dist(Starts[Particle], Targets[Target]);
					if (Scratch.CostStamps[Node] == SearchStamp && NewCost >= Scratch.Costs[Node])
					{
						if constexpr (bProfile)
						{
							++Profile->CostSkips;
						}
						continue;
					}

					Scratch.CostStamps[Node] = SearchStamp;
					Scratch.Costs[Node] = NewCost;
					Via[Target] = Particle;
					const double Remaining = Next == INDEX_NONE ? 0.0 :
						FMath::Max(0.0, FVector::DotProduct(GoalPosition - Starts[Next], Axis));
					if constexpr (bProfile)
					{
						++(Next == INDEX_NONE ? Profile->GoalEdges : Profile->QueuedOwners);
					}
					Push({Node, NewCost, NewCost + Remaining});
				}
				else
				{
					if (VisitStamp[Target] == SearchStamp)
					{
						if constexpr (bProfile)
						{
							++Profile->VisitedSkips;
						}
						continue;
					}
					if (Next == INDEX_NONE)
					{
						if constexpr (bProfile)
						{
							++Profile->GoalEdges;
						}
						Via[Target] = Particle;
						return true;
					}

					if (!DirectionFilter.Allows(Starts[Next]))
					{
						if constexpr (bProfile)
						{
							++Profile->DirectionSkips;
						}
						continue;
					}

					const double Progress = FVector::DotProduct(Starts[Next] - Origin, Axis);
					VisitStamp[Target] = SearchStamp;
					Via[Target] = Particle;
					if constexpr (bProfile)
					{
						++Profile->QueuedOwners;
					}
					Push({Next, 0.0, -Progress});
				}
			}
		}
		return false;
	}

	// 부위 로컬 좌표 Starts의 구체가 Assigned에서 받은 Targets 인덱스 중 허용 거리보다 먼 배정을 교환 사슬로 고친다.
	// 먼 배정의 목표를 임시로 비우고, 구체가 허용 거리 안에 있는 목표를 가져갈 때 기존 소유 구체를 다음 후보로 탐색한다.
	// 기본 사영 그리디는 방향 범위를 60도, 90도, 무제한 순으로 넓힌다. 비교용 BFS와 방향 제한 A*도 같은 단계를 거친다.
	// 성공하면 사슬의 배정을 바꾸고, 실패하면 첫 구체의 원래 배정을 복구한다. 성공 횟수를 반환하고 Stats에 탐색 비용을 기록한다.
	// bProfile이면 Profile에 새 목표 목록을 만든 비용과, 재사용한 목록을 검사한 횟수까지 기록한다.
	template <bool bProfile>
	int32 RepairLongMoves(TConstArrayView<FVector> Starts, TConstArrayView<FVector> Targets, const FPointGrid& Grid,
		const FSwarmAssignSettings& Settings, TArray<int32>& Assigned, FSwarmAssignStats& Stats,
		FSwarmFindWithinStats* Profile)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(Swarm_Domino);
		const uint64 SetupStart = FPlatformTime::Cycles64();
		FSwarmAssignTimings& Timings = Stats.Timings;
		const int32 Count = Starts.Num();
		const double Threshold = Settings.LongMoveThreshold;
		const double ThresholdSquared = Threshold * Threshold;

		// 먼 짝을 먼 순서(같으면 구체 번호 순)로 모은다.
		TArray<TPair<double, int32>> LongStarts;

		for (int32 Start = 0; Start < Count; ++Start)
		{
			const double DistSquared = FVector::DistSquared(Starts[Start], Targets[Assigned[Start]]);

			if (DistSquared > ThresholdSquared)
			{
				LongStarts.Emplace(DistSquared, Start);
			}
		}

		if (LongStarts.IsEmpty() || Settings.MaxLongMoveRepairs <= 0)
		{
			Timings.DominoSetupMs = FPlatformTime::ToMilliseconds64(FPlatformTime::Cycles64() - SetupStart);
			return 0;
		}

		LongStarts.Sort([](const TPair<double, int32>& A, const TPair<double, int32>& B)
		{
			return A.Key != B.Key ? A.Key > B.Key : A.Value < B.Value;
		});

		TArray<int32> Owner;
		Owner.Init(INDEX_NONE, Count);

		for (int32 Start = 0; Start < Count; ++Start)
		{
			Owner[Assigned[Start]] = Start;
		}

		// 구체마다 기준 이내 목표 목록. 필요한 구체만 처음 쓸 때 만든다.
		TArray<TArray<int32>> Reachable;
		Reachable.SetNum(Count);
		TArray<bool> bReachableBuilt;
		bReachableBuilt.Init(false, Count);

		// 목표별 방문 표시는 시도 번호로 구분해 매번 배열을 비우지 않는다. Via[t]는 t로 옮겨 갈 구체다.
		TArray<int32> VisitStamp;
		VisitStamp.Init(INDEX_NONE, Count);
		TArray<int32> Via;
		Via.Init(INDEX_NONE, Count);
		FProjectionSearchScratch ProjectionScratch;
		int32 Repaired = 0;
		int32 Attempts = 0;
		int32 SearchStamp = 0;
		uint64 CollectCycles = 0;
		uint64 SortAndStoreCycles = 0;
		uint64 SearchCycles = 0;
		uint64 ApplyCycles = 0;
#if WITH_DEV_AUTOMATION_TESTS
		if (Settings.DominoSearch == ESwarmDominoSearch::ProjectionAStar
			|| Settings.DominoSearch == ESwarmDominoSearch::ProjectionAStarWithDirectionLimit)
		{
			ProjectionScratch.CostStamps.Init(INDEX_NONE, Count + 1);
			ProjectionScratch.ClosedStamps.Init(INDEX_NONE, Count);
			ProjectionScratch.Costs.SetNumUninitialized(Count + 1);
		}
#endif

		// 구체의 부위 로컬 시작점에서 허용 거리 안에 있는 목표 인덱스를 처음 조회할 때만 만든다.
		const auto GetReachable = [&](int32 Particle, FSwarmDominoPassStats& PassStats) -> const TArray<int32>&
		{
			if constexpr (bProfile)
			{
				++Profile->ReachableCalls;
			}
			if (!bReachableBuilt[Particle])
			{
				Grid.FindWithin<bProfile>(Starts[Particle], Threshold, Reachable[Particle], CollectCycles, SortAndStoreCycles, Profile);
				bReachableBuilt[Particle] = true;
				++PassStats.RangeQueries;
			}
			return Reachable[Particle];
		};

#if WITH_DEV_AUTOMATION_TESTS
		TArray<int32> Queue;
		// First 구체에서 빈 목표 Goal까지 이번 방향 조건으로 FIFO 탐색을 한 번 실행하고, 경로를 찾으면 Via에 기록한다.
		const auto SearchBreadthFirst = [&](int32 First, int32 Goal, EDominoDirectionLimit DirectionLimit,
			FSwarmDominoPassStats& PassStats)
		{
			bool bFound = false;
			Queue.Reset();
			Queue.Add(First);
			int32 Head = 0;

			for (; Head < Queue.Num() && Head < Settings.MaxSearchNodes && !bFound; ++Head)
			{
				const int32 Particle = Queue[Head];
				const FDominoDirectionFilter DirectionFilter(DirectionLimit, Starts[Particle], Targets[Goal]);
				for (int32 Target : GetReachable(Particle, PassStats))
				{
					if constexpr (bProfile)
					{
						++Profile->ExaminedCandidates;
					}
					if (VisitStamp[Target] == SearchStamp || Target == Assigned[Particle])
					{
						if constexpr (bProfile)
						{
							++(Target == Assigned[Particle] ? Profile->OwnTargetSkips : Profile->VisitedSkips);
						}
						continue;
					}

					const int32 Next = Owner[Target];
					if (Next != INDEX_NONE && !DirectionFilter.Allows(Starts[Next]))
					{
						if constexpr (bProfile)
						{
							++Profile->DirectionSkips;
						}
						continue;
					}

					VisitStamp[Target] = SearchStamp;
					Via[Target] = Particle;
					if (Next == INDEX_NONE)
					{
						if constexpr (bProfile)
						{
							++Profile->GoalEdges;
						}
						bFound = true;
						break;
					}

					if constexpr (bProfile)
					{
						++Profile->QueuedOwners;
					}
					Queue.Add(Next);
				}
			}

			PassStats.Expanded += Head;
			PassStats.NodeLimitHits += !bFound && Head < Queue.Num() && Head >= Settings.MaxSearchNodes ? 1 : 0;
			return bFound;
		};
#endif

		Timings.DominoSetupMs = FPlatformTime::ToMilliseconds64(FPlatformTime::Cycles64() - SetupStart);

		for (const TPair<double, int32>& Long : LongStarts)
		{
			if (Attempts >= Settings.MaxLongMoveRepairs)
			{
				break;
			}

			const int32 First = Long.Value;
			const int32 Goal = Assigned[First];

			// 앞선 사슬에 끼어 이미 기준 이내로 옮겨졌으면 건너뛴다.
			if (FVector::DistSquared(Starts[First], Targets[Goal]) <= ThresholdSquared)
			{
				continue;
			}

			++Attempts;
			Assigned[First] = INDEX_NONE;
			Owner[Goal] = INDEX_NONE;
			bool bFound = false;
			const uint64 SearchStart = FPlatformTime::Cycles64();
#if WITH_DEV_AUTOMATION_TESTS
			if (Settings.DominoSearch == ESwarmDominoSearch::ProjectionAStar)
			{
				FSwarmDominoPassStats& PassStats = Stats.AStarPass;
				++PassStats.Searches;
				++SearchStamp;

				bFound = SearchProjection<true, false, bProfile>(Starts, Targets, Assigned, Owner, First, Goal, Settings, SearchStamp,
					VisitStamp, Via, EDominoDirectionLimit::Unrestricted, ProjectionScratch, PassStats, GetReachable, Profile);
				PassStats.Failures += bFound ? 0 : 1;
			}
			else
#endif
			{
				static_assert(UE_ARRAY_COUNT(Stats.DominoPasses) == UE_ARRAY_COUNT(DominoDirectionLimits));
				for (int32 Pass = 0; Pass < UE_ARRAY_COUNT(DominoDirectionLimits) && !bFound; ++Pass)
				{
					FSwarmDominoPassStats& PassStats = Stats.DominoPasses[Pass];
					const EDominoDirectionLimit DirectionLimit = DominoDirectionLimits[Pass];
					++PassStats.Searches;
					++SearchStamp;

#if WITH_DEV_AUTOMATION_TESTS
					if (Settings.DominoSearch == ESwarmDominoSearch::BreadthFirst)
					{
						bFound = SearchBreadthFirst(First, Goal, DirectionLimit, PassStats);
					}
					else if (Settings.DominoSearch == ESwarmDominoSearch::ProjectionAStarWithDirectionLimit)
					{
						bFound = SearchProjection<true, true, bProfile>(Starts, Targets, Assigned, Owner, First, Goal, Settings, SearchStamp,
							VisitStamp, Via, DirectionLimit, ProjectionScratch, PassStats, GetReachable, Profile);
					}
					else
#endif
					{
						bFound = SearchProjection<false, true, bProfile>(Starts, Targets, Assigned, Owner, First, Goal, Settings, SearchStamp,
							VisitStamp, Via, DirectionLimit, ProjectionScratch, PassStats, GetReachable, Profile);
					}
					PassStats.Failures += bFound ? 0 : 1;
				}
			}

			const uint64 ApplyStart = FPlatformTime::Cycles64();
			SearchCycles += ApplyStart - SearchStart;
			if (!bFound)
			{
				Assigned[First] = Goal;
				Owner[Goal] = First;
				ApplyCycles += FPlatformTime::Cycles64() - ApplyStart;
				continue;
			}

			// 빈 목표(Goal)에서 거꾸로 따라가며 한 칸씩 민다. 각 구체는 자기 목표를 비우고 Via로 기록된 목표로 옮긴다.
#if WITH_DEV_AUTOMATION_TESTS
			int32 ChainLength = 0;
#endif
			for (int32 Target = Goal; Target != INDEX_NONE;)
			{
				const int32 Particle = Via[Target];
				const int32 Previous = Assigned[Particle];
				Assigned[Particle] = Target;
				Owner[Target] = Particle;
				Target = Previous;
#if WITH_DEV_AUTOMATION_TESTS
				++ChainLength;
				check(ChainLength <= Count);
#endif
			}

#if WITH_DEV_AUTOMATION_TESTS
			Stats.ChainLengthSum += ChainLength;
			Stats.MaxChainLength = FMath::Max(Stats.MaxChainLength, ChainLength);
#endif
			++Repaired;
			ApplyCycles += FPlatformTime::Cycles64() - ApplyStart;
		}

		Timings.DominoCollectMs = FPlatformTime::ToMilliseconds64(CollectCycles);
		Timings.DominoSortAndStoreMs = FPlatformTime::ToMilliseconds64(SortAndStoreCycles);
		Timings.DominoBFSMs = FPlatformTime::ToMilliseconds64(SearchCycles - CollectCycles - SortAndStoreCycles);
		Timings.DominoApplyMs = FPlatformTime::ToMilliseconds64(ApplyCycles);
#if WITH_DEV_AUTOMATION_TESTS
		Stats.RepairAttempts = Attempts;
		Timings.DominoHeapMs = FPlatformTime::ToMilliseconds64(ProjectionScratch.HeapCycles);
#endif
		return Repaired;
	}
}

// 부위 로컬 시작점 Starts를 격자에 넣고, Targets 배열 순서대로 가장 가까운 미배정 구체를 즉시 고른다.
// 전체 배정 후 기준보다 먼 이동을 도미노로 고친다. OutTargetIndices[i]는 Starts[i]가 받은 Targets 인덱스다.
// 입력 개수와 격자 설정이 유효하면 true를 반환하고, OutStats가 있으면 거리·탐색 깊이·단계별 시간과 활성 계측 통계를 기록한다.
bool FSwarmTargetAssigner::Assign(TConstArrayView<FVector> Starts, TConstArrayView<FVector> Targets,
	const FSwarmAssignSettings& Settings, TArray<int32>& OutTargetIndices, FSwarmAssignStats* OutStats)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(Swarm_Assign);
	const double StartTime = FPlatformTime::Seconds();
	OutTargetIndices.Reset();

	if (Starts.Num() != Targets.Num() || !(Settings.CellSize > 0.0))
	{
		return false;
	}

	const int32 Count = Starts.Num();
	FSwarmAssignStats Stats;

	if (Count > 0)
	{
		double StageStart = FPlatformTime::Seconds();
		// 현재 단계의 경과 시간(ms)을 반환하고 다음 단계의 시작 시각을 기록한다.
		const auto FinishStage = [&StageStart]()
		{
			const double Now = FPlatformTime::Seconds();
			const double ElapsedMs = (Now - StageStart) * 1000.0;
			StageStart = Now;
			return ElapsedMs;
		};

		{
			FPointGrid StartGrid(Starts, Settings.CellSize);
			Stats.Timings.GridMs = FinishStage();
			OutTargetIndices.SetNumUninitialized(Count);

			for (int32 Target = 0; Target < Count; ++Target)
			{
				const int32 Start = StartGrid.TakeNearest(Targets[Target], Stats);
				OutTargetIndices[Start] = Target;
			}
			Stats.Timings.FindNearestMs = FinishStage();
		}

		for (int32 Start = 0; Start < Count; ++Start)
		{
			Stats.GreedyLongMoves += FVector::Dist(Starts[Start], Targets[OutTargetIndices[Start]]) > Settings.LongMoveThreshold ? 1 : 0;
		}

#if WITH_DEV_AUTOMATION_TESTS
		if (Settings.bCaptureGreedyAssignment)
		{
			Stats.GreedyTargetIndices = OutTargetIndices;
		}
#endif
		StageStart = FPlatformTime::Seconds();
		if (Stats.GreedyLongMoves > 0 && Settings.MaxLongMoveRepairs > 0)
		{
			const FPointGrid TargetGrid(Targets, Settings.CellSize);
			Stats.Timings.GridMs += FinishStage();
#if WITH_DEV_AUTOMATION_TESTS
			if (Settings.bProfileFindWithin)
			{
				Stats.Repaired = RepairLongMoves<true>(Starts, Targets, TargetGrid, Settings, OutTargetIndices, Stats, &Stats.FindWithin);
			}
			else
#endif
			{
				Stats.Repaired = RepairLongMoves<false>(Starts, Targets, TargetGrid, Settings, OutTargetIndices, Stats, nullptr);
			}
			Stats.Timings.DominoMs = FinishStage();
		}

		double MoveSum = 0.0;

		for (int32 Start = 0; Start < Count; ++Start)
		{
			const double Move = FVector::Dist(Starts[Start], Targets[OutTargetIndices[Start]]);
			MoveSum += Move;
			Stats.MaxMove = FMath::Max(Stats.MaxMove, Move);
			Stats.LongMoves += Move > Settings.LongMoveThreshold ? 1 : 0;
		}

		Stats.AverageMove = MoveSum / Count;
	}

	Stats.Milliseconds = (FPlatformTime::Seconds() - StartTime) * 1000.0;

	if (OutStats)
	{
		*OutStats = MoveTemp(Stats);
	}

	return true;
}
