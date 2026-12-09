#include "CoreMinimal.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Boss/SwarmBossManager.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "Misc/StringOutputDevice.h"
#include "Projectiles/SwarmProjectile.h"

#if WITH_EDITOR
#include "Editor.h"
#include "GameFramework/PlayerController.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Tests/AutomationEditorCommon.h"
#endif

struct FSwarmRebalanceAssignmentTest
{
	using FResult = ASwarmBossManager::FRebalanceTestResult;

	// 월드 Transform에 매니저를 생성한다. BeginPlay 전에 시작 개수 Count와 형태 Definition을 지정하고 피격 자동 재분배를 끈다.
	static ASwarmBossManager* SpawnBoss(UWorld& World, USwarmFormDefinition& Definition, int32 Count,
		const FTransform& Transform = FTransform::Identity)
	{
		ASwarmBossManager* Boss = World.SpawnActorDeferred<ASwarmBossManager>(ASwarmBossManager::StaticClass(), Transform);
		if (Boss)
		{
			Boss->SetFormDefinition(&Definition);
			Boss->InitialParticleCount = Count;
			Boss->SetAutoRebalanceOnLoss(false);
			Boss->FinishSpawning(Transform);
		}
		return Boss;
	}

	// 두 실행에서 매니저별 중앙 배열의 같은 ParticleId가 같은 부위, 로컬 위치·목표, 남은 시간과 인스턴스 번호를 갖는지 비교한다.
	static bool CheckParticles(FAutomationTestBase& Test, TConstArrayView<FSwarmParticle> Expected,
		TConstArrayView<FSwarmParticle> Actual)
	{
		if (!Test.TestEqual(TEXT("Particle array sizes match"), Actual.Num(), Expected.Num()))
		{
			return false;
		}

		for (int32 ParticleId = 0; ParticleId < Expected.Num(); ++ParticleId)
		{
			const FSwarmParticle& A = Expected[ParticleId];
			const FSwarmParticle& B = Actual[ParticleId];
			if (A.bActive != B.bActive || A.PartId != B.PartId || A.LocalPosition != B.LocalPosition
				|| A.TargetLocalPosition != B.TargetLocalPosition || A.RemainingMoveTime != B.RemainingMoveTime
				|| A.InstanceIndex != B.InstanceIndex)
			{
				Test.AddError(FString::Printf(TEXT("Particle state differs for ParticleId=%d"), ParticleId));
				return false;
			}
		}
		return true;
	}

	// 재분배에서 처리한 부위 목록이 같은지, 각 부위의 ParticleId 순서대로 목표 인덱스가 모두 일치하는지 확인한다.
	static void CheckAssignments(FAutomationTestBase& Test, const FResult& Serial, const FResult& Parallel)
	{
		Test.TestEqual(TEXT("Number of assigned parts matches"), Parallel.TargetIndicesByPart.Num(), Serial.TargetIndicesByPart.Num());
		for (const auto& Pair : Serial.TargetIndicesByPart)
		{
			const TArray<int32>* ParallelIndices = Parallel.TargetIndicesByPart.Find(Pair.Key);
			Test.TestTrue(FString::Printf(TEXT("Exact assignment indices match for %s"), *UEnum::GetValueAsString(Pair.Key)),
				ParallelIndices && *ParallelIndices == Pair.Value);
		}
	}

	// 몸통 48개와 양팔 각 24개인 임시 보스 두 대로 같은 피격을 재현한다. 빈 목표와 배정 실패도 실제 매니저 경로를 거친다.
	static bool Verify(FAutomationTestBase& Test)
	{
		UWorld* World = UWorld::CreateWorld(EWorldType::Game, false);
		if (!Test.TestNotNull(TEXT("Test world"), World))
		{
			return false;
		}
		ON_SCOPE_EXIT { World->DestroyWorld(false); };

		USwarmFormDefinition* Definition = NewObject<USwarmFormDefinition>();
		constexpr ESwarmPartId Torso = ESwarmPartId::Torso;
		constexpr ESwarmPartId LeftArm = ESwarmPartId::LeftArm;
		constexpr ESwarmPartId RightArm = ESwarmPartId::RightArm;
		Definition->Parts.AddDefaulted_GetRef().AllocationWeight = 2;
		for (ESwarmPartId Arm : {LeftArm, RightArm})
		{
			FSwarmPartDefinition& Part = Definition->Parts.AddDefaulted_GetRef();
			Part.PartId = Arm;
			Part.ParentPartId = Torso;
			Part.BoxHalfExtentsRatio = FVector(0.45, 0.45, 1.0);
			Part.ParentAnchor = FVector(0, Arm == LeftArm ? -1 : 1, 0);
			Part.ChildAnchor = -Part.ParentAnchor;
			Part.Gap = 150.0f;
		}

		ASwarmBossManager* Serial = SpawnBoss(*World, *Definition, 96);
		ASwarmBossManager* Parallel = SpawnBoss(*World, *Definition, 96);
		if (!Test.TestNotNull(TEXT("Serial boss"), Serial) || !Test.TestNotNull(TEXT("Parallel boss"), Parallel))
		{
			return false;
		}

		const int32 RemovedIds[] = {48, 49, 50, 51, 52, 53, 54, 55};
		const TPair<ESwarmPartId, int32> RegularCounts[] = {{Torso, 44}, {LeftArm, 22}, {RightArm, 22}};
		const TPair<ESwarmPartId, int32> EmptyArmCounts[] = {{Torso, 56}, {LeftArm, 0}, {RightArm, 32}};
		const TConstArrayView<TPair<ESwarmPartId, int32>> Cases[] = {RegularCounts, EmptyArmCounts};

		for (const auto Counts : Cases)
		{
			if (!Test.TestTrue(TEXT("Regenerate identical initial placement"), Serial->GenerateInitialParts() && Parallel->GenerateInitialParts())
				|| !Test.TestTrue(TEXT("Remove the same eight left arm IDs"),
					Serial->RemoveHitParticles(RemovedIds) == 8 && Parallel->RemoveHitParticles(RemovedIds) == 8)
				|| !CheckParticles(Test, Serial->GetParticles(), Parallel->GetParticles()))
			{
				return false;
			}

			FResult SerialResult;
			SerialResult.bForceSingleThread = true;
			FResult ParallelResult;
			TGuardValue SerialProbe(Serial->RebalanceTestResult, &SerialResult);
			TGuardValue ParallelProbe(Parallel->RebalanceTestResult, &ParallelResult);

			if (!Test.TestTrue(TEXT("Both arms rebalance on each path"),
				Serial->RebalanceToCounts(Counts) && Parallel->RebalanceToCounts(Counts)))
			{
				return false;
			}

			CheckAssignments(Test, SerialResult, ParallelResult);
			CheckParticles(Test, Serial->GetParticles(), Parallel->GetParticles());
			for (const auto& Pair : Counts)
			{
				const TArray<int32>* Indices = ParallelResult.TargetIndicesByPart.Find(Pair.Key);
				Test.TestTrue(TEXT("Changed part ran Assign with its exact target count"), Indices && Indices->Num() == Pair.Value);
			}
			ParallelResult.TargetIndicesByPart.Reset();
			Test.TestTrue(TEXT("Already balanced returns success without any assignment"),
				Parallel->RebalanceToCounts(Counts) && ParallelResult.TargetIndicesByPart.IsEmpty());
		}

		if (!Test.TestTrue(TEXT("Generate left arm targets for assignment failure"), Parallel->GenerateInitialParts())
			|| !Test.TestEqual(TEXT("Remove left arm particles again"), Parallel->RemoveHitParticles(RemovedIds), 8))
		{
			return false;
		}

		// 왼팔은 최초 24개 목표를 재사용하게 해 샘플링을 건너뛴다. 간격을 0으로 만들어 Assign에서만 실패시킨다.
		FSwarmSamplingSettings& InvalidSettings = Parallel->Parts.FindChecked(LeftArm).SamplingSettings;
		InvalidSettings.SpacingMargin = -2 * InvalidSettings.ParticleRadius;
		const TPair<ESwarmPartId, int32> FailureCounts[] = {{Torso, 40}, {LeftArm, 24}, {RightArm, 24}};
		const TArray<FSwarmParticle> BeforeFailure = Parallel->GetParticles();
		Test.TestFalse(TEXT("An invalid assignment rejects the entire rebalance"), Parallel->RebalanceToCounts(FailureCounts));
		CheckParticles(Test, BeforeFailure, Parallel->GetParticles());
		Test.TestEqual(TEXT("Torso instances stay in place after assignment failure"), Parallel->GetPartInstances(Torso)->GetInstanceCount(), 48);
		Test.TestEqual(TEXT("Left arm instances stay in place after assignment failure"), Parallel->GetPartInstances(LeftArm)->GetInstanceCount(), 16);
		return !Test.HasAnyErrors();
	}

	// 크기별로 같은 거인과 왼팔 피격 ID를 재생성하고 실행 순서를 번갈아 가며 측정한다. 준비용 최초 생성·제거는 측정 밖이다.
	static bool Benchmark(FAutomationTestBase& Test)
	{
		USwarmFormDefinition* Definition = LoadObject<USwarmFormDefinition>(nullptr, TEXT("/Game/Data/DA_GiantForm.DA_GiantForm"));
		UWorld* World = UWorld::CreateWorld(EWorldType::Game, false);
		if (!Test.TestNotNull(TEXT("Benchmark world"), World))
		{
			return false;
		}
		ON_SCOPE_EXIT { World->DestroyWorld(false); };
		if (!Test.TestNotNull(TEXT("Giant form asset"), Definition))
		{
			return false;
		}

		constexpr int32 WarmupCount = 3;
		constexpr int32 SampleCount = 21;
		constexpr int32 RemovedCount = 32;
		for (int32 Count : {2000, 10000})
		{
			ASwarmBossManager* Boss = SpawnBoss(*World, *Definition, Count);
			if (!Test.TestNotNull(TEXT("Benchmark boss"), Boss) || !Boss->GenerateInitialParts())
			{
				return false;
			}

			const TArray<int32> RemovedIds = Boss->SelectPartParticleIds(ESwarmPartId::LeftArm, RemovedCount);
			if (!Test.TestEqual(TEXT("Left arm IDs for the fixed hit"), RemovedIds.Num(), RemovedCount))
			{
				return false;
			}

			TArray<double> AssignmentSamples[2];
			TArray<double> RebalanceSamples[2];
			for (int32 Iteration = 0; Iteration < WarmupCount + SampleCount; ++Iteration)
			{
				for (int32 Pass = 0; Pass < 2; ++Pass)
				{
					const int32 Mode = (Pass + Iteration) % 2;
					if (!Boss->GenerateInitialParts() || Boss->RemoveHitParticles(RemovedIds) != RemovedCount)
					{
						Test.AddError(TEXT("Could not restore the fixed hit before measuring"));
						return false;
					}

					FResult Result;
					Result.bForceSingleThread = Mode == 0;
					TGuardValue Probe(Boss->RebalanceTestResult, &Result);
					if (!Boss->RebalancePartsFromDefinition() || !Result.TargetIndicesByPart.Contains(ESwarmPartId::LeftArm)
						|| !Result.TargetIndicesByPart.Contains(ESwarmPartId::RightArm))
					{
						Test.AddError(TEXT("The fixed hit must rebalance both arms"));
						return false;
					}

					if (Iteration >= WarmupCount)
					{
						AssignmentSamples[Mode].Add(Result.AssignmentMs);
						RebalanceSamples[Mode].Add(Result.RebalanceMs);
						UE_LOG(LogTemp, Display, TEXT("[SwarmRebalanceSample] %d,%s,%d,%.6f,%.6f"), Count,
							Mode == 0 ? TEXT("serial") : TEXT("parallel"), Iteration - WarmupCount + 1,
							Result.AssignmentMs, Result.RebalanceMs);
					}
				}
			}

			for (int32 Mode = 0; Mode < 2; ++Mode)
			{
				AssignmentSamples[Mode].Sort();
				RebalanceSamples[Mode].Sort();
				Test.AddInfo(FString::Printf(TEXT("[SwarmRebalanceMedian] %d,%s,%d,%.6f,%.6f; LeftArm IDs %d..%d"), Count,
					Mode == 0 ? TEXT("serial") : TEXT("parallel"), SampleCount, AssignmentSamples[Mode][SampleCount / 2],
					RebalanceSamples[Mode][SampleCount / 2], RemovedIds[0], RemovedIds.Last()));
			}
		}
		return true;
	}

	// 같은 피격을 적용한 결과에서 구체 ID, 부위 로컬 시작·목표 좌표, 최초 목표 배정이 일치하는지 확인한다.
	// 각 알고리즘의 최종 배정은 같은 알고리즘의 기준 실행과 비교하고, 1:1 관계 및 저장소 적용도 확인한다.
	static bool CheckDominoResult(FAutomationTestBase& Test, const FResult& InputReference, const FResult& ModeReference,
		const FResult& Actual, TConstArrayView<FSwarmParticle> Particles)
	{
		if (Actual.PartProbes.Num() == 0 || Actual.PartProbes.Num() != InputReference.PartProbes.Num())
		{
			Test.AddError(TEXT("The same nonempty set of parts must be assigned"));
			return false;
		}

		for (const auto& Pair : Actual.PartProbes)
		{
			const auto& Probe = Pair.Value;
			const auto* Expected = InputReference.PartProbes.Find(Pair.Key);
			const TArray<int32>& Indices = Actual.TargetIndicesByPart.FindChecked(Pair.Key);
			const TArray<int32>* ExpectedIndices = ModeReference.TargetIndicesByPart.Find(Pair.Key);
			if (!Expected || Probe.ParticleIds != Expected->ParticleIds || Probe.Starts != Expected->Starts
				|| Probe.Targets != Expected->Targets || Probe.Stats.GreedyLongMoves != Expected->Stats.GreedyLongMoves
				|| (Actual.bDetailedDominoProbe && Probe.Stats.GreedyTargetIndices != Expected->Stats.GreedyTargetIndices)
				|| Probe.Settings.CellSize != Expected->Settings.CellSize
				|| Probe.Settings.LongMoveThreshold != Expected->Settings.LongMoveThreshold
				|| Probe.Settings.MaxSearchNodes != Expected->Settings.MaxSearchNodes
				|| Probe.Settings.MaxLongMoveRepairs != Expected->Settings.MaxLongMoveRepairs
				|| !ExpectedIndices || Indices != *ExpectedIndices || Indices.Num() != Probe.Targets.Num()
				|| Indices.Num() != Probe.ParticleIds.Num() || Indices.Num() != Expected->Stats.GreedyTargetIndices.Num())
			{
				Test.AddError(FString::Printf(TEXT("Controlled input or repeated assignment differs for %s"),
					*UEnum::GetValueAsString(Pair.Key)));
				return false;
			}

			TBitArray<> Seen(false, Indices.Num());
			int32 LongMoves = 0;
			for (int32 Index = 0; Index < Indices.Num(); ++Index)
			{
				const int32 Target = Indices[Index];
				if (!Probe.Targets.IsValidIndex(Target) || Seen[Target])
				{
					Test.AddError(TEXT("The final assignment must use each target exactly once"));
					return false;
				}
				Seen[Target] = true;

				const double Distance = FVector::Dist(Probe.Starts[Index], Probe.Targets[Target]);
				const bool bLong = Distance > Probe.Settings.LongMoveThreshold;
				LongMoves += bLong ? 1 : 0;
				const FSwarmParticle& Particle = Particles[Probe.ParticleIds[Index]];
				if ((bLong && Target != Expected->Stats.GreedyTargetIndices[Index]) || !Particle.bActive
					|| Particle.PartId != Pair.Key || Particle.TargetLocalPosition != Probe.Targets[Target])
				{
					Test.AddError(FString::Printf(TEXT("Invalid domino move or applied target for ParticleId=%d"),
						Probe.ParticleIds[Index]));
					return false;
				}
			}
			if (!Test.TestEqual(TEXT("Count long assignments by particle"), Probe.Stats.LongMoves, LongMoves))
			{
				return false;
			}
		}
		return true;
	}

	// 재분배 한 번의 게임 스레드 경과 시간과 부위별 통계를 CSV 형식으로 기록한다.
	// 도미노와 후보 조회 단계는 부위별 시간의 합이고, MaxPartAssign은 가장 오래 걸린 부위의 Assign 시간이다.
	static void LogDominoSample(int32 Count, const TCHAR* Hit, const TCHAR* Mode, int32 Sample, const FResult& Result)
	{
		int32 Attempts = 0, Repaired = 0, LongBefore = 0, LongAfter = 0, MaxChain = 0;
		int32 Queries = 0, Limits = 0, Searches = 0, FailedSearches = 0;
		int64 Expanded = 0, ChainSum = 0;
		double Domino = 0.0, Collect = 0.0, Sort = 0.0, Heap = 0.0, MaxPartAssign = 0.0, TotalMove = 0.0, MaxMove = 0.0;
		for (const auto& Pair : Result.PartProbes)
		{
			const auto& Probe = Pair.Value;
			const FSwarmAssignStats& Stats = Probe.Stats;
			for (const FSwarmDominoPassStats* Pass : {&Stats.DominoPasses[0], &Stats.DominoPasses[1],
				&Stats.DominoPasses[2], &Stats.AStarPass})
			{
				Expanded += Pass->Expanded;
				Queries += Pass->RangeQueries;
				Limits += Pass->NodeLimitHits;
				Searches += Pass->Searches;
				FailedSearches += Pass->Failures;
			}
			Attempts += Stats.RepairAttempts;
			Repaired += Stats.Repaired;
			LongBefore += Stats.GreedyLongMoves;
			LongAfter += Stats.LongMoves;
			ChainSum += Stats.ChainLengthSum;
			MaxChain = FMath::Max(MaxChain, Stats.MaxChainLength);
			TotalMove += Stats.AverageMove * Probe.Starts.Num();
			MaxMove = FMath::Max(MaxMove, Stats.MaxMove);
			Domino += Stats.Timings.DominoMs;
			Collect += Stats.Timings.DominoCollectMs;
			Sort += Stats.Timings.DominoSortAndStoreMs;
			Heap += Stats.Timings.DominoHeapMs;
			MaxPartAssign = FMath::Max(MaxPartAssign, Stats.Milliseconds);
		}

		UE_LOG(LogTemp, Display, TEXT("[SwarmDominoSample] %d,%s,%s,%d,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%d,%d,%lld,%d,%d,%d,%d,%d,%d,%lld,%d,%.6f,%.6f"),
			Count, Hit, Mode, Sample, Result.RebalanceMs, Result.AssignmentMs, MaxPartAssign, Domino, Collect, Sort, Heap,
			Attempts, Repaired, Expanded, Queries, Limits, Searches, FailedSearches, LongBefore, LongAfter, ChainSum,
			MaxChain, TotalMove, MaxMove);
	}

	// 같은 입력에서 계측 활성 여부에 따른 재분배 경과 시간과, 워커별 조회 시간 합계 및 연산 수를 CSV로 기록한다.
	static void LogFindWithinSample(int32 Count, const TCHAR* Mode, int32 Sample, const FResult& Result)
	{
		FSwarmFindWithinStats Query;
		double DominoMs = 0.0;
		double SlowestAssignMs = 0.0;
		for (const auto& Pair : Result.PartProbes)
		{
			const FSwarmAssignStats& Stats = Pair.Value.Stats;
			Query.Accumulate(Stats.FindWithin);
			DominoMs += Stats.Timings.DominoMs;
			SlowestAssignMs = FMath::Max(SlowestAssignMs, Stats.Milliseconds);
		}

		UE_LOG(LogTemp, Display, TEXT("[SwarmFindWithinSample] %d,%s,%d,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%lld,%lld,%lld,%lld,%lld,%d,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld"),
			Count, Mode, Sample, Result.RebalanceMs, Result.AssignmentMs, DominoMs, SlowestAssignMs,
			FPlatformTime::ToMilliseconds64(Query.GetTotalCycles()), FPlatformTime::ToMilliseconds64(Query.SetupCycles),
			FPlatformTime::ToMilliseconds64(Query.ScanCycles), FPlatformTime::ToMilliseconds64(Query.SortCycles),
			FPlatformTime::ToMilliseconds64(Query.StoreCycles), FPlatformTime::ToMilliseconds64(Query.ReleaseCycles),
			Query.Calls, Query.VisitedCells, Query.OccupiedCells, Query.DistanceChecks, Query.FoundCandidates, Query.MaxCandidates,
			Query.FoundArrayGrowths, Query.OutArrayGrowths, Query.ReachableCalls, Query.ExaminedCandidates,
			Query.OwnTargetSkips, Query.VisitedSkips, Query.DirectionSkips, Query.CostSkips, Query.QueuedOwners, Query.GoalEdges);
	}

	// 계측을 켠 부위에서 실제 조회 수와 캐시 적중, 검사한 후보의 처리 결과가 탐색 단계 통계와 일치하는지 확인한다.
	static bool CheckFindWithinCounters(FAutomationTestBase& Test, const FResult& Result)
	{
		for (const auto& Pair : Result.PartProbes)
		{
			const FSwarmAssignStats& Stats = Pair.Value.Stats;
			const FSwarmFindWithinStats& Query = Stats.FindWithin;
			if (!Result.bProfileFindWithin)
			{
				if (!Test.TestTrue(TEXT("The uninstrumented assignment leaves detailed counters empty"),
					Query.Calls == 0 && Query.ReachableCalls == 0 && Query.GetTotalCycles() == 0))
				{
					return false;
				}
				continue;
			}

			int64 Queries = Stats.AStarPass.RangeQueries;
			int64 Expanded = Stats.AStarPass.Expanded;
			for (const FSwarmDominoPassStats& Pass : Stats.DominoPasses)
			{
				Queries += Pass.RangeQueries;
				Expanded += Pass.Expanded;
			}
			const int64 Classified = Query.OwnTargetSkips + Query.VisitedSkips + Query.DirectionSkips + Query.CostSkips
				+ Query.QueuedOwners + Query.GoalEdges;
			if (!Test.TestTrue(TEXT("Detailed counters account for every query, expansion, and examined candidate"),
				Query.Calls == Queries && Query.ReachableCalls == Expanded && Query.ExaminedCandidates == Classified
				&& Query.Calls <= Query.ReachableCalls && Query.OccupiedCells <= Query.VisitedCells
				&& Query.FoundCandidates <= Query.DistanceChecks && Query.MaxCandidates <= Query.FoundCandidates))
			{
				return false;
			}
		}
		return true;
	}

	// DA_GiantForm으로 이전 왼팔 고정 피격과 추가 부위·손실량을 재현한다.
	// bMeasureFindWithin이면 왼팔 고정 피격에서 사영 그리디를 계측 켬·끔으로 반복하고 구체별 최종 목표가 일치하는지 확인한다.
	// 일반 비교는 BFS, 사영 그리디, 두 A*로 실행한다. 샘플 0은 최초 배정 확인과 힙 계측용이며, 시간 비교에는 샘플 1부터 사용한다.
	static bool BenchmarkDomino(FAutomationTestBase& Test, bool bMeasureFindWithin = false)
	{
		USwarmFormDefinition* Definition = LoadObject<USwarmFormDefinition>(nullptr, TEXT("/Game/Data/DA_GiantForm.DA_GiantForm"));
		UWorld* World = UWorld::CreateWorld(EWorldType::Game, false);
		if (!Test.TestNotNull(TEXT("Domino benchmark world"), World))
		{
			return false;
		}
		GEngine->CreateNewWorldContext(EWorldType::Game).SetCurrentWorld(World);
		ON_SCOPE_EXIT
		{
			GEngine->DestroyWorldContext(World);
			World->DestroyWorld(false);
		};
		if (!Test.TestNotNull(TEXT("Giant form asset"), Definition))
		{
			return false;
		}

		struct FHit
		{
			const TCHAR* Name;
			ESwarmPartId Part;
			int32 Removed;
			int32 OnlyCount;
		};
		const FHit Hits[] = {
			{TEXT("LeftArm32"), ESwarmPartId::LeftArm, 32, 0},
			{TEXT("Torso128"), ESwarmPartId::Torso, 128, 6000},
			{TEXT("RightLeg256"), ESwarmPartId::RightLeg, 256, 10000},
		};
		const ESwarmDominoSearch DominoModes[] = {ESwarmDominoSearch::BreadthFirst, ESwarmDominoSearch::ProjectionGreedy,
			ESwarmDominoSearch::ProjectionAStar, ESwarmDominoSearch::ProjectionAStarWithDirectionLimit};
		const ESwarmDominoSearch ProfileModes[] = {ESwarmDominoSearch::ProjectionGreedy, ESwarmDominoSearch::ProjectionGreedy};
		const TConstArrayView<ESwarmDominoSearch> Modes = bMeasureFindWithin
			? TConstArrayView<ESwarmDominoSearch>(ProfileModes) : TConstArrayView<ESwarmDominoSearch>(DominoModes);
		const TCHAR* ModeNames[] = {TEXT("BFS"), TEXT("Greedy"), TEXT("AStar"), TEXT("AStarDirectional")};
		constexpr int32 Warmups = 3;
		constexpr int32 Samples = 21;
		const int32 ModeCount = Modes.Num();
		if (bMeasureFindWithin)
		{
			UE_LOG(LogTemp, Display, TEXT("[SwarmFindWithinColumns] count,mode,sample,rebalance_ms,assignment_ms,domino_sum_ms,slowest_assign_ms,findwithin_ms,setup_ms,scan_ms,sort_ms,store_ms,release_ms,calls,cells,occupied,distance_checks,found,max_found,found_growth,out_growth,reachable,examined,own,visited,direction,cost,enqueued,goal"));
		}
		else
		{
			UE_LOG(LogTemp, Display, TEXT("[SwarmDominoColumns] count,hit,mode,sample,rebalance_ms,assignment_ms,slowest_part_assign_ms,domino_sum_ms,collect_sum_ms,sort_sum_ms,heap_sum_ms,attempts,repaired,expanded,range_queries,cap_hits,searches,failed_searches,long_before,long_after,chain_sum,chain_max,move_total_cm,move_max_cm"));
		}

		for (int32 Count : {2000, 4000, 6000, 8000, 10000})
		{
			ASwarmBossManager* Boss = SpawnBoss(*World, *Definition, Count);
			if (!Test.TestNotNull(TEXT("Domino benchmark boss"), Boss) || !Boss->GenerateInitialParts())
			{
				return false;
			}
			for (const FHit& Hit : Hits)
			{
				if (Hit.OnlyCount != 0 && (bMeasureFindWithin || Hit.OnlyCount != Count))
				{
					continue;
				}
				if (!Boss->GenerateInitialParts())
				{
					return false;
				}
				const TArray<int32> RemovedIds = Boss->SelectPartParticleIds(Hit.Part, Hit.Removed);
				if (!Test.TestEqual(TEXT("The fixed hit contains the requested number of IDs"), RemovedIds.Num(), Hit.Removed))
				{
					return false;
				}
				UE_LOG(LogTemp, Display, TEXT("[SwarmDominoHit] %d,%s,%d,%d,%d"), Count, Hit.Name, Hit.Removed,
					RemovedIds[0], RemovedIds.Last());

				TArray<FSwarmParticle> PostHitParticles;
				FResult Reference[UE_ARRAY_COUNT(DominoModes)];
				const int32 Iterations = Hit.OnlyCount == 0 ? Warmups + Samples : 1;
				for (int32 Iteration = 0; Iteration <= Iterations; ++Iteration)
				{
					for (int32 Pass = 0; Pass < ModeCount; ++Pass)
					{
						const int32 Mode = (Pass + Iteration) % ModeCount;
						const TCHAR* ModeName = bMeasureFindWithin ? (Mode == 0 ? TEXT("off") : TEXT("on")) : ModeNames[Mode];
						if (!Boss->GenerateInitialParts() || Boss->RemoveHitParticles(RemovedIds) != Hit.Removed)
						{
							Test.AddError(TEXT("Could not restore the fixed hit"));
							return false;
						}
						if (Iteration == 0 && Mode == 0)
						{
							PostHitParticles = Boss->GetParticles();
						}
						if (!CheckParticles(Test, PostHitParticles, Boss->GetParticles()))
						{
							return false;
						}

						FResult Result;
						Result.bProbeDomino = true;
						Result.bDetailedDominoProbe = Iteration == 0;
						Result.bProfileFindWithin = bMeasureFindWithin && Mode == 1;
						Result.DominoSearch = Modes[Mode];
						TGuardValue Probe(Boss->RebalanceTestResult, &Result);
						const FResult& InputReference = Iteration == 0 && Mode == 0 ? Result : Reference[0];
						const FResult& ModeReference = bMeasureFindWithin ? InputReference : (Iteration == 0 ? Result : Reference[Mode]);
						if (!Boss->RebalancePartsFromDefinition()
							|| !CheckDominoResult(Test, InputReference, ModeReference, Result, Boss->GetParticles())
							|| (bMeasureFindWithin && !CheckFindWithinCounters(Test, Result)))
						{
							Test.AddError(FString::Printf(TEXT("Domino comparison failed: %d, %s, %s, iteration %d"),
								Count, Hit.Name, ModeName, Iteration));
							return false;
						}
						if (Iteration == 0 || Iteration > Warmups)
						{
							const int32 Sample = Iteration == 0 ? 0 : Iteration - Warmups;
							if (bMeasureFindWithin)
							{
								LogFindWithinSample(Count, ModeName, Sample, Result);
							}
							else
							{
								LogDominoSample(Count, Hit.Name, ModeName, Sample, Result);
							}
						}
						if (Iteration == 0)
						{
							Reference[Mode] = MoveTemp(Result);
						}
					}
				}
			}
			Boss->Destroy();
		}
		return !Test.HasAnyErrors();
	}

	// 콘솔에서 피격 저장을 켠 뒤 PIE 월드에 관통 투사체를 발사해 실제 재분배 입력을 저장한다.
	// 월드를 넘기지 않은 콘솔 명령도 기본 PIE 월드의 네 탐색 결과를 출력하며, 재실행 전후 구체 상태가 같은지 확인한다.
	static bool VerifyHitCapture(FAutomationTestBase& Test)
	{
		UWorld* World = UWorld::CreateWorld(EWorldType::PIE, false);
		if (!Test.TestNotNull(TEXT("Hit capture world"), World))
		{
			return false;
		}
		FWorldContext& PlayContext = GEngine->CreateNewWorldContext(EWorldType::PIE);
		PlayContext.PIEInstance = 0;
		PlayContext.SetCurrentWorld(World);
		ON_SCOPE_EXIT
		{
			GEngine->DestroyWorldContext(World);
			World->DestroyWorld(false);
		};

		USwarmFormDefinition* Definition = NewObject<USwarmFormDefinition>();
		Definition->Parts.AddDefaulted_GetRef().AllocationWeight = 2;
		FSwarmPartDefinition& Arm = Definition->Parts.AddDefaulted_GetRef();
		Arm.PartId = ESwarmPartId::LeftArm;
		Arm.ParentPartId = ESwarmPartId::Torso;
		Arm.ParentAnchor = FVector(0, -1, 0);
		Arm.ChildAnchor = -Arm.ParentAnchor;
		Arm.Gap = 150.0f;

		ASwarmBossManager* Boss = SpawnBoss(*World, *Definition, 96);
		if (!Test.TestNotNull(TEXT("Hit capture boss"), Boss) || !Boss->GenerateInitialParts())
		{
			return false;
		}
		Boss->SetAutoRebalanceOnLoss(true);

		IConsoleManager& Console = IConsoleManager::Get();
		FStringOutputDevice Output;
		Test.TestTrue(TEXT("Compare before arming reports that no capture is ready"),
			Console.ProcessUserConsoleInput(TEXT("Swarm.Domino.CompareHit"), Output, nullptr) && Output.Contains(TEXT("No capture is ready")));

		Output.Reset();
		if (!Test.TestTrue(TEXT("Arm the next capture from outside the PIE viewport"),
			Console.ProcessUserConsoleInput(TEXT("Swarm.Domino.CaptureHit"), Output, nullptr) && Output.Contains(TEXT("Armed"))))
		{
			return false;
		}

		FTransform ParticleWorld;
		UInstancedStaticMeshComponent* Torso = Boss->GetPartInstances(ESwarmPartId::Torso);
		if (!Test.TestTrue(TEXT("A target particle has a world position"), Torso && Torso->GetInstanceTransform(0, ParticleWorld, true)))
		{
			return false;
		}
		const FVector Direction = FVector::ForwardVector;
		ASwarmProjectile* Projectile = World->SpawnActor<ASwarmProjectile>(ParticleWorld.GetLocation() - Direction * 500.0,
			FRotator::ZeroRotator);
		if (!Test.TestNotNull(TEXT("Player projectile"), Projectile))
		{
			return false;
		}
		Projectile->Launch(Direction, 6000.0f, 25.0f, Boss);
		Projectile->Advance(0.25f);
		if (!Test.TestTrue(TEXT("The projectile removed particles and queued the live rebalance"),
			Projectile->GetTotalRemovedCount() > 0 && Boss->IsRebalancePending()))
		{
			return false;
		}
		// 명중한 틱에는 구간을 유지하므로, 보스 바깥에서 한 틱 더 진행해 피해 구간을 닫는다.
		Projectile->Advance(0.05f);
		if (!Test.TestEqual(TEXT("Leaving the boss closes the projectile damage window"), Boss->GetOpenDamageWindowCount(), 0))
		{
			return false;
		}

		Boss->Tick(0.01f);
		const TArray<FSwarmParticle> BeforeCompare = Boss->GetParticles();
		Output.Reset();
		Test.TestTrue(TEXT("Replay from outside the PIE viewport finds the captured inputs"),
			Console.ProcessUserConsoleInput(TEXT("Swarm.Domino.CompareHit"), Output, nullptr));
		Test.TestTrue(TEXT("All four search results were printed"), Output.Contains(TEXT("BFS | Assign wall"))
			&& Output.Contains(TEXT("Greedy | Assign wall")) && Output.Contains(TEXT("AStar | Assign wall"))
			&& Output.Contains(TEXT("AStarDirectional | Assign wall")));
		Test.TestTrue(TEXT("The comparison prints search counts by direction pass"), Output.Contains(TEXT("Searches 60/90/free ")));
		CheckParticles(Test, BeforeCompare, Boss->GetParticles());
		return !Test.HasAnyErrors();
	}

#if WITH_EDITOR
	// PIE에서 고정 피격을 재생한다. 생성과 피격은 앞선 프레임에서 끝내고, 측정 프레임에서는 직접 재분배를 한 번 호출한다.
	// Swarm_DominoPIESample CPU 이벤트를 포함하는 게임 스레드 프레임과 각 부위의 Assign 이벤트를 추적에서 찾는다.
	static void QueueDominoPIE(FAutomationTestBase& Test)
	{
		struct FRun
		{
			ASwarmBossManager* Boss = nullptr;
			TArray<int32> RemovedIds;
			TArray<FSwarmParticle> PostHitParticles;
			int32 CountIndex = 0;
			int32 Iteration = 0;
			int32 Pass = 0;
			bool bPrepared = false;
			double Start = FPlatformTime::Seconds();
		};
		const TSharedRef<FRun> Run = MakeShared<FRun>();
		ADD_LATENT_AUTOMATION_COMMAND(FStartPIECommand(false));
		ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([Run, &Test]()
		{
			UWorld* World = GEditor->PlayWorld;
			APlayerController* Player = World ? World->GetFirstPlayerController() : nullptr;
			if (!Player)
			{
				if (FPlatformTime::Seconds() - Run->Start < 45.0)
				{
					return false;
				}
				Test.AddError(TEXT("PIE player did not start"));
				return true;
			}

			constexpr int32 Counts[] = {2000, 4000, 6000, 8000, 10000};
			constexpr ESwarmDominoSearch Modes[] = {ESwarmDominoSearch::BreadthFirst, ESwarmDominoSearch::ProjectionGreedy,
				ESwarmDominoSearch::ProjectionAStar, ESwarmDominoSearch::ProjectionAStarWithDirectionLimit};
			const TCHAR* Names[] = {TEXT("BFS"), TEXT("Greedy"), TEXT("AStar"), TEXT("AStarDirectional")};
			constexpr int32 Warmups = 3;
			constexpr int32 Samples = 21;
			constexpr int32 Removed = 32;
			const int32 Count = Counts[Run->CountIndex];
			const int32 Mode = (Run->Iteration + Run->Pass) % UE_ARRAY_COUNT(Modes);

			if (!Run->Boss)
			{
				USwarmFormDefinition* Definition = LoadObject<USwarmFormDefinition>(nullptr, TEXT("/Game/Data/DA_GiantForm.DA_GiantForm"));
				if (!Test.TestNotNull(TEXT("PIE giant form asset"), Definition))
				{
					return true;
				}
				FVector ViewLocation;
				FRotator ViewRotation;
				Player->GetPlayerViewPoint(ViewLocation, ViewRotation);
				const FTransform Placement(ViewLocation + ViewRotation.Vector() * 1200.0);
				Run->Boss = SpawnBoss(*World, *Definition, Count, Placement);
				if (!Test.TestNotNull(TEXT("PIE benchmark boss"), Run->Boss))
				{
					return true;
				}
			}

			if (!Run->bPrepared)
			{
				Run->Boss->SetActorTickEnabled(false);
				if (!Run->Boss->GenerateInitialParts())
				{
					Test.AddError(TEXT("Could not generate the fixed PIE placement"));
					return true;
				}
				if (Run->RemovedIds.IsEmpty())
				{
					Run->RemovedIds = Run->Boss->SelectPartParticleIds(ESwarmPartId::LeftArm, Removed);
				}
				if (Run->RemovedIds.Num() != Removed || Run->Boss->RemoveHitParticles(Run->RemovedIds) != Removed)
				{
					Test.AddError(TEXT("Could not restore the fixed PIE hit"));
					return true;
				}
				if (Run->PostHitParticles.IsEmpty())
				{
					Run->PostHitParticles = Run->Boss->GetParticles();
				}
				if (!CheckParticles(Test, Run->PostHitParticles, Run->Boss->GetParticles()))
				{
					return true;
				}
				Run->bPrepared = true;
				return false;
			}

			FResult Result;
			Result.DominoSearch = Modes[Mode];
			Result.bRecordAssignment = false;
			bool bSucceeded;
			{
				TGuardValue Probe(Run->Boss->RebalanceTestResult, &Result);
				TRACE_CPUPROFILER_EVENT_SCOPE(Swarm_DominoPIESample);
				bSucceeded = Run->Boss->RebalancePartsFromDefinition();
			}
			if (!Test.TestTrue(TEXT("PIE rebalance succeeds"), bSucceeded))
			{
				return true;
			}
			UE_LOG(LogTemp, Display, TEXT("[SwarmDominoPIE] %d,%s,%d,%llu"), Count, Names[Mode],
				Run->Iteration - Warmups + 1, GFrameCounter);
			Run->Boss->SetActorTickEnabled(true);
			Run->bPrepared = false;
			if (++Run->Pass < UE_ARRAY_COUNT(Modes))
			{
				return false;
			}
			Run->Pass = 0;
			if (++Run->Iteration < Warmups + Samples)
			{
				return false;
			}

			Run->Iteration = 0;
			Run->Boss->Destroy();
			Run->Boss = nullptr;
			Run->RemovedIds.Reset();
			Run->PostHitParticles.Reset();
			return ++Run->CountIndex == UE_ARRAY_COUNT(Counts);
		}));
		ADD_LATENT_AUTOMATION_COMMAND(FEndPlayMapCommand);
	}
#endif
};

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSwarmParallelAssignmentTest, "SwarmBoss.Stage2.ParallelRebalanceAssignment",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

// 실제 재분배 경로에서 구체별 목표, 빈 부위와 실패 시 상태 보존을 검증한다.
bool FSwarmParallelAssignmentTest::RunTest(const FString& Parameters)
{
	return FSwarmRebalanceAssignmentTest::Verify(*this);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSwarmDominoHitCaptureTest, "SwarmBoss.Stage2.DominoHitCapture",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

// PIE에서 콘솔로 피격 저장을 켜고 투사체를 맞힌 뒤, 동일 입력을 재실행한 네 가지 탐색 결과를 검증한다.
bool FSwarmDominoHitCaptureTest::RunTest(const FString& Parameters)
{
	return FSwarmRebalanceAssignmentTest::VerifyHitCapture(*this);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSwarmAssignmentBenchmark, "SwarmBoss.Performance.RebalancePartAssignment",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::PerfFilter)

// 같은 에디터 빌드에서 고정 피격으로 직렬·병렬 재분배의 경과 시간을 비교한다.
bool FSwarmAssignmentBenchmark::RunTest(const FString& Parameters)
{
	return FSwarmRebalanceAssignmentTest::Benchmark(*this);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSwarmDominoBenchmark, "SwarmBoss.Performance.DominoSearch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::PerfFilter)

// 같은 거인과 고정 피격 입력으로 네 탐색의 배정 품질과 실제 병렬 재분배 경과 시간을 비교한다.
bool FSwarmDominoBenchmark::RunTest(const FString& Parameters)
{
	return FSwarmRebalanceAssignmentTest::BenchmarkDomino(*this);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSwarmFindWithinBenchmark, "SwarmBoss.Performance.FindWithin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::PerfFilter)

// 고정 피격의 사영 그리디 재분배를 조회 계측 켬·끔으로 반복하고, 구체별 목표 인덱스와 계측 횟수를 검증한다.
bool FSwarmFindWithinBenchmark::RunTest(const FString& Parameters)
{
	return FSwarmRebalanceAssignmentTest::BenchmarkDomino(*this, true);
}

#if WITH_EDITOR
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSwarmDominoPIEBenchmark, "SwarmBoss.Performance.DominoPIE",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::PerfFilter)

// 렌더링을 켠 PIE 세션에서 고정 피격 재분배를 실행하고 전체 게임 스레드 프레임을 CPU 추적에 남긴다.
bool FSwarmDominoPIEBenchmark::RunTest(const FString& Parameters)
{
	FSwarmRebalanceAssignmentTest::QueueDominoPIE(*this);
	return true;
}
#endif

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSwarmDominoSearchTest, "SwarmBoss.Stage2.DominoSearch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

// 고정된 부위 로컬 좌표로 확장 한도, 세 방향 단계의 재시도, FIFO와 사영 우선순위의 차이, A*의 비용 갱신을 검증한다.
bool FSwarmDominoSearchTest::RunTest(const FString& Parameters)
{
	const FVector LineStarts[] = {FVector(10, 0, 0), FVector(20, 0, 0), FVector(30, 0, 0)};
	const FVector LineTargets[] = {FVector(20, 0, 0), FVector(10, 0, 0), FVector::ZeroVector};
	const TArray<int32> Original{1, 0, 2};
	const TArray<int32> Repaired{2, 1, 0};
	FSwarmAssignSettings Settings;
	Settings.LongMoveThreshold = 10.0;
	TArray<int32> Assignment;
	FSwarmAssignStats Stats;

	for (ESwarmDominoSearch Mode : {ESwarmDominoSearch::BreadthFirst, ESwarmDominoSearch::ProjectionGreedy,
		ESwarmDominoSearch::ProjectionAStar, ESwarmDominoSearch::ProjectionAStarWithDirectionLimit})
	{
		Settings.DominoSearch = Mode;
		Settings.MaxSearchNodes = 2;
		TestTrue(TEXT("Assignment accepts valid inputs even when no repair completes"),
			FSwarmTargetAssigner::Assign(LineStarts, LineTargets, Settings, Assignment, &Stats));
		TestTrue(TEXT("Failed search restores the entire initial assignment"), Assignment == Original);
		TestEqual(TEXT("Failed repair count"), Stats.RepairAttempts - Stats.Repaired, 1);
		const int32 Limits = Stats.DominoPasses[0].NodeLimitHits + Stats.DominoPasses[1].NodeLimitHits +
			Stats.DominoPasses[2].NodeLimitHits + Stats.AStarPass.NodeLimitHits;
		TestEqual(TEXT("Direction-limited modes have a cap per pass, unrestricted A* has one"), Limits,
			Mode == ESwarmDominoSearch::ProjectionAStar ? 1 : 3);

		Settings.MaxSearchNodes = 3;
		TestTrue(TEXT("Run at the exact required expansion limit"),
			FSwarmTargetAssigner::Assign(LineStarts, LineTargets, Settings, Assignment, &Stats));
		TestTrue(TEXT("The three-particle chain applies at the cap"), Assignment == Repaired);
		TestEqual(TEXT("Exactly three targets change in the chain"), Stats.MaxChainLength, 3);
		TestEqual(TEXT("Every move satisfies the threshold"), Stats.LongMoves, 0);
	}

	const FVector BranchStarts[] = {
		FVector(8, 52, 0), FVector(36, 36, 0), FVector(12, 36, 0),
		FVector(52, 44, 0), FVector(40, 52, 0), FVector(68, 36, 0)
	};
	const FVector BranchTargets[] = {
		FVector(64, 36, 0), FVector(12, 32, 0), FVector(16, 40, 0),
		FVector(60, 64, 0), FVector(40, 52, 0), FVector(64, 56, 0)
	};
	Settings.LongMoveThreshold = 30.0;
	Settings.MaxSearchNodes = 4096;
	Settings.bCaptureGreedyAssignment = true;

	Settings.DominoSearch = ESwarmDominoSearch::ProjectionGreedy;
	const TArray<int32> ExpectedGreedy{2, 0, 1, 3, 4, 5};
	TestTrue(TEXT("Projection greedy follows the farthest progress"),
		FSwarmTargetAssigner::Assign(BranchStarts, BranchTargets, Settings, Assignment, &Stats) && Assignment == ExpectedGreedy);

	// x=35 구체에서 x=33 구체를 거쳐야 하므로 전방 반구 제한까지 모두 풀어야 사슬을 찾는다.
	const FVector DetourStarts[] = {FVector::ZeroVector, FVector(35, 25, 0), FVector(33, 42, 0),
		FVector(68, 56, 0), FVector(92, 28, 0)};
	const FVector DetourTargets[] = {DetourStarts[1], DetourStarts[2], DetourStarts[3], DetourStarts[4], FVector(90, 0, 0)};
	const TArray<int32> RepairedDetour{0, 1, 2, 3, 4};
	// 첫 연결이 목표 방향과 약 74도이므로 두 번째 단계에서 사슬을 찾는다.
	const FVector SideStarts[] = {FVector::ZeroVector, FVector(0, 20, 0)};
	const FVector SideTargets[] = {SideStarts[1], FVector(43, 12, 0)};
	const TArray<int32> RepairedSide{0, 1};
	Settings.LongMoveThreshold = 44.0;
	Settings.bProfileFindWithin = true;
	for (ESwarmDominoSearch Mode : {ESwarmDominoSearch::BreadthFirst, ESwarmDominoSearch::ProjectionGreedy,
		ESwarmDominoSearch::ProjectionAStarWithDirectionLimit})
	{
		Settings.DominoSearch = Mode;
		TestTrue(TEXT("The backward detour is repaired in the unrestricted pass"),
			FSwarmTargetAssigner::Assign(DetourStarts, DetourTargets, Settings, Assignment, &Stats) && Assignment == RepairedDetour);
		TestEqual(TEXT("A backward detour fails the 60-degree pass"), Stats.DominoPasses[0].Failures, 1);
		TestEqual(TEXT("A backward detour fails the 90-degree pass"), Stats.DominoPasses[1].Failures, 1);
		TestEqual(TEXT("A backward detour runs the unrestricted pass"), Stats.DominoPasses[2].Searches, 1);
		TestTrue(TEXT("The detailed counters include rejected directions"), Stats.FindWithin.DirectionSkips > 0);

		TestTrue(TEXT("The sideways chain is repaired in the 90-degree pass"),
			FSwarmTargetAssigner::Assign(SideStarts, SideTargets, Settings, Assignment, &Stats) && Assignment == RepairedSide);
		TestEqual(TEXT("A sideways chain fails the 60-degree pass"), Stats.DominoPasses[0].Failures, 1);
		TestEqual(TEXT("A sideways chain runs the 90-degree pass"), Stats.DominoPasses[1].Searches, 1);
		TestEqual(TEXT("A sideways chain does not need the unrestricted pass"), Stats.DominoPasses[2].Searches, 0);
	}
	Settings.bProfileFindWithin = false;

	// 두 후보가 모두 60도를 통과한다. BFS는 먼저 들어온 가까운 후보, 그리디는 사영값이 더 큰 후보를 확장한다.
	const FVector AlignmentStarts[] = {FVector::ZeroVector, FVector(70, 70, 0), FVector(67, 0, 0)};
	const FVector AlignmentTargets[] = {AlignmentStarts[1], AlignmentStarts[2], FVector(130, 0, 0)};
	const TArray<int32> OffAxisFirst{0, 2, 1};
	const TArray<int32> AxisFirst{1, 0, 2};
	Settings.LongMoveThreshold = 101.0;
	Settings.DominoSearch = ESwarmDominoSearch::BreadthFirst;
	TestTrue(TEXT("FIFO expands the closest reachable candidate that entered the queue first"),
		FSwarmTargetAssigner::Assign(AlignmentStarts, AlignmentTargets, Settings, Assignment, &Stats) && Assignment == AxisFirst);
	TestEqual(TEXT("BFS repairs the chain in the 60-degree pass"), Stats.DominoPasses[0].Failures, 0);
	Settings.DominoSearch = ESwarmDominoSearch::ProjectionGreedy;
	TestTrue(TEXT("The heap expands the allowed candidate with the greatest projection"),
		FSwarmTargetAssigner::Assign(AlignmentStarts, AlignmentTargets, Settings, Assignment, &Stats) && Assignment == OffAxisFirst);
	TestEqual(TEXT("Greedy repairs the chain in the 60-degree pass"), Stats.DominoPasses[0].Failures, 0);

	// 처음 발견한 종료 경로의 비용은 약 48.40cm다. 열린 후보의 비용을 낮춰 약 40.82cm인 사슬을 찾는다.
	Settings.DominoSearch = ESwarmDominoSearch::ProjectionAStar;
	Settings.LongMoveThreshold = 30.0;
	const TArray<int32> ExpectedInitial{2, 5, 1, 3, 4, 0};
	const TArray<int32> ExpectedAStar{2, 4, 1, 3, 5, 0};
	TestTrue(TEXT("A* updates the open candidate and the terminal path before applying the chain"),
		FSwarmTargetAssigner::Assign(BranchStarts, BranchTargets, Settings, Assignment, &Stats) && Assignment == ExpectedAStar);
	TestTrue(TEXT("The branch fixture has the expected initial owners"), Stats.GreedyTargetIndices == ExpectedInitial);
	TestEqual(TEXT("The reconstructed cheaper path has two moves"), Stats.MaxChainLength, 2);
	TestEqual(TEXT("No out-of-range move remains"), Stats.LongMoves, 0);
	return !HasAnyErrors();
}

#endif
