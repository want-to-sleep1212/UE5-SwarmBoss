#include "Swarm/SwarmTargetAssigner.h"

#include "HAL/PlatformTime.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

namespace
{
	// 부위 로컬 좌표를 CellSize 간격의 격자 칸 번호로 바꾼다. 음수 좌표도 칸 경계에서 내림한다.
	FIntVector ToCell(const FVector& Position, double CellSize)
	{
		return FIntVector(
			FMath::FloorToInt32(Position.X / CellSize),
			FMath::FloorToInt32(Position.Y / CellSize),
			FMath::FloorToInt32(Position.Z / CellSize));
	}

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
				const FIntVector Cell = ToCell(Points[Index], CellSize);
				Cells.FindOrAdd(Cell).Add(Index);
				MinCell = FIntVector(FMath::Min(MinCell.X, Cell.X), FMath::Min(MinCell.Y, Cell.Y), FMath::Min(MinCell.Z, Cell.Z));
				MaxCell = FIntVector(FMath::Max(MaxCell.X, Cell.X), FMath::Max(MaxCell.Y, Cell.Y), FMath::Max(MaxCell.Z, Cell.Z));
			}
		}

		// 미배정 구체가 남아 있을 때 호출한다. 부위 로컬 목표 Point에서 가장 가까운 시작점 인덱스를 반환하고 격자에서 제거한다.
		// 같은 거리에서는 인덱스가 작은 구체를 고르며, 마지막으로 방문한 겹과 직접 비교 여부를 Stats에 기록한다.
		int32 TakeNearest(const FVector& Point, FSwarmAssignStats& Stats)
		{
			const FIntVector Center = ToCell(Point, CellSize);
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

			const FIntVector BestCell = ToCell(Points[BestIndex], CellSize);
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
		// 주변 칸에서 후보를 모으는 시간과, 정렬해 Out으로 옮기는 시간을 사이클 단위로 누적한다.
		void FindWithin(const FVector& Point, double Radius, TArray<int32>& Out,
			uint64& CollectCycles, uint64& SortAndStoreCycles) const
		{
			const uint64 CollectStart = FPlatformTime::Cycles64();
			Out.Reset();
			const FIntVector Lo = ToCell(Point - FVector(Radius), CellSize);
			const FIntVector Hi = ToCell(Point + FVector(Radius), CellSize);
			const double RadiusSquared = Radius * Radius;
			TArray<TPair<double, int32>> Found;

			for (int32 X = FMath::Max(Lo.X, MinCell.X); X <= FMath::Min(Hi.X, MaxCell.X); ++X)
			{
				for (int32 Y = FMath::Max(Lo.Y, MinCell.Y); Y <= FMath::Min(Hi.Y, MaxCell.Y); ++Y)
				{
					for (int32 Z = FMath::Max(Lo.Z, MinCell.Z); Z <= FMath::Min(Hi.Z, MaxCell.Z); ++Z)
					{
						if (const TArray<int32>* CellTargets = Cells.Find(FIntVector(X, Y, Z)))
						{
							for (int32 Target : *CellTargets)
							{
								const double DistSquared = FVector::DistSquared(Point, Points[Target]);

								if (DistSquared <= RadiusSquared)
								{
									Found.Emplace(DistSquared, Target);
								}
							}
						}
					}
				}
			}

			const uint64 SortStart = FPlatformTime::Cycles64();
			Found.Sort([](const TPair<double, int32>& A, const TPair<double, int32>& B)
			{
				return A.Key != B.Key ? A.Key < B.Key : A.Value < B.Value;
			});

			for (const TPair<double, int32>& Pair : Found)
			{
				Out.Add(Pair.Value);
			}

			SortAndStoreCycles += FPlatformTime::Cycles64() - SortStart;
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

	// 그리디 결과에서 LongMoveThreshold보다 먼 짝을 도미노(증가 경로)로 고친다. 고친 수를 반환한다.
	// 구체 수와 목표 수가 같으므로 먼 짝 (P, 먼 목표 G)를 풀면 빈 목표는 G 하나뿐이다. "구체 q가 기준 이내로 갈 수 있는 목표 t"를
	// 간선으로 보고 P에서 BFS를 하며, 주인이 있는 목표에 닿으면 그 주인이 밀려나 다음 목표를 찾는다. G에 처음 닿은 경로가
	// 건드리는 구체 수가 가장 적은 사슬이고, 사슬을 따라 짝을 한 칸씩 옮기면 사슬 안 모든 이동이 기준 이내다.
	// 비용 변화(새 거리 - 옛 거리)가 음수일 수 있어 다익스트라 대신 간선 수만 세는 BFS를 쓴다.
	// 경로를 못 찾거나 탐색 노드가 MaxSearchNodes를 넘으면 그 짝은 그리디 결과 그대로 둔다.
	// 현재 구체에서 다음 구체의 시작점으로 향하는 방향을 빈 목표 방향과 비교한다. 내적 0.5, 0, 방향 제한 없음 순으로 재시도한다.
// Stats에 단계별 시간과 방향 조건별 탐색 결과를 기록한다.
	int32 RepairLongMoves(TConstArrayView<FVector> Starts, TConstArrayView<FVector> Targets, const FPointGrid& Grid,
		const FSwarmAssignSettings& Settings, TArray<int32>& Assigned, FSwarmAssignStats& Stats)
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
		TArray<int32> Queue;
		int32 Repaired = 0;
		int32 Attempts = 0;
		int32 SearchStamp = 0;
		uint64 CollectCycles = 0;
		uint64 SortAndStoreCycles = 0;
		uint64 BFSCycles = 0;
		uint64 ApplyCycles = 0;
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
			const uint64 BFSStart = FPlatformTime::Cycles64();
			for (int32 Pass = 0; Pass < UE_ARRAY_COUNT(Stats.DominoPasses) && !bFound; ++Pass)
			{
				FSwarmDominoPassStats& PassStats = Stats.DominoPasses[Pass];
				++PassStats.Searches;
				++SearchStamp;
				Queue.Reset();
				Queue.Add(First);

				const bool bLimitDirection = Pass < 2;
				const bool bLimitTo60Degrees = Pass == 0;
				int32 Head = 0;

				for (; Head < Queue.Num() && Head < Settings.MaxSearchNodes && !bFound; ++Head)
				{
					const int32 Particle = Queue[Head];
					const FVector& Start = Starts[Particle];
					const FVector ToGoal = Targets[Goal] - Start;
					const double GoalLengthSquared = bLimitTo60Degrees ? ToGoal.SizeSquared() : 0.0;
					if (!bReachableBuilt[Particle])
					{
						Grid.FindWithin(Start, Threshold, Reachable[Particle], CollectCycles, SortAndStoreCycles);
						bReachableBuilt[Particle] = true;
						++PassStats.RangeQueries;
					}

					for (int32 Target : Reachable[Particle])
					{
						if (VisitStamp[Target] == SearchStamp || Target == Assigned[Particle])
						{
							continue;
						}

						const int32 Next = Owner[Target];
						if (bLimitDirection && Next != INDEX_NONE)
						{
							const FVector ToNext = Starts[Next] - Start;
							const double Dot = FVector::DotProduct(ToNext, ToGoal);
							// 내적을 길이로 나누는 대신 제곱해서 비교한다. 길이가 0이면 통과시킨다.
							if (Dot < 0.0 || (bLimitTo60Degrees &&
								FMath::Square(Dot) < 0.25 * ToNext.SizeSquared() * GoalLengthSquared))
							{
								continue;
							}
						}

						VisitStamp[Target] = SearchStamp;
						Via[Target] = Particle;
						if (Next == INDEX_NONE)
						{
							bFound = true;
							break;
						}

						Queue.Add(Next);
					}
				}

				PassStats.Expanded += Head;
				if (!bFound)
				{
					++PassStats.Failures;
				}
			}

			const uint64 ApplyStart = FPlatformTime::Cycles64();
			BFSCycles += ApplyStart - BFSStart;
			if (!bFound)
			{
				Assigned[First] = Goal;
				Owner[Goal] = First;
				ApplyCycles += FPlatformTime::Cycles64() - ApplyStart;
				continue;
			}

			// 빈 목표(Goal)에서 거꾸로 따라가며 한 칸씩 민다. 각 구체는 자기 목표를 비우고 Via로 기록된 목표로 옮긴다.
			for (int32 Target = Goal; Target != INDEX_NONE;)
			{
				const int32 Particle = Via[Target];
				const int32 Previous = Assigned[Particle];
				Assigned[Particle] = Target;
				Owner[Target] = Particle;
				Target = Previous;
			}

			++Repaired;
			ApplyCycles += FPlatformTime::Cycles64() - ApplyStart;
		}

		Timings.DominoCollectMs = FPlatformTime::ToMilliseconds64(CollectCycles);
		Timings.DominoSortAndStoreMs = FPlatformTime::ToMilliseconds64(SortAndStoreCycles);
		Timings.DominoBFSMs = FPlatformTime::ToMilliseconds64(BFSCycles - CollectCycles - SortAndStoreCycles);
		Timings.DominoApplyMs = FPlatformTime::ToMilliseconds64(ApplyCycles);
		return Repaired;
	}
}

// 부위 로컬 시작점 Starts를 격자에 넣고, Targets 배열 순서대로 가장 가까운 미배정 구체를 즉시 고른다.
// 전체 배정 후 기준보다 먼 이동을 도미노로 고친다. OutTargetIndices[i]는 Starts[i]가 받은 Targets 인덱스다.
// 입력 개수와 격자 설정이 유효하면 true를 반환하고, OutStats가 있으면 거리·탐색 깊이·단계별 시간을 기록한다.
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

		StageStart = FPlatformTime::Seconds();
		if (Stats.GreedyLongMoves > 0 && Settings.MaxLongMoveRepairs > 0)
		{
			const FPointGrid TargetGrid(Targets, Settings.CellSize);
			Stats.Timings.GridMs += FinishStage();
			Stats.Repaired = RepairLongMoves(Starts, Targets, TargetGrid, Settings, OutTargetIndices, Stats);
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
		*OutStats = Stats;
	}

	return true;
}
