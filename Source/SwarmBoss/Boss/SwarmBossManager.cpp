#include "SwarmBossManager.h"
#include "SwarmBossAnimationComponent.h"
#include "SwarmBossCameraManager.h"

#include "Async/ParallelFor.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/SceneComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "Boss/SwarmFormDefinition.h"
#include "Boss/SwarmTransferPlanner.h"
#include "Swarm/SwarmGridCoordinates.h"
#include "Swarm/SwarmShapeSampler.h"
#include "Swarm/SwarmTargetAssigner.h"
#include "HAL/PlatformTime.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "UObject/ConstructorHelpers.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Engine/Engine.h"
#include "HAL/IConsoleManager.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogSwarmBossManager, Log, All);

namespace
{
	// 피격 격자의 셀 크기를 정할 때만 사용하는 기준 투사체 반지름(cm).
	constexpr double ReferenceProjectileRadius = 15.0;

#if WITH_DEV_AUTOMATION_TESTS
	TAutoConsoleVariable<int32> CVarSwarmFindWithinStats(TEXT("Swarm.Domino.FindWithinStats"), 0,
		TEXT("Set to 1 to profile FindWithin in PIE and in a separate comparison replay."));

	struct FDominoHitPartInput
	{
		ESwarmPartId PartId = ESwarmPartId::None;
		TArray<FVector> Starts;
		TArray<FVector> Targets;
		FSwarmAssignSettings Settings;
		TArray<int32> LiveTargetIndices;
	};

	struct FDominoHitCapture
	{
		TWeakObjectPtr<UWorld> World;
		TArray<TPair<ESwarmPartId, int32>> RemovedParticles;
		TArray<FDominoHitPartInput> Parts;
		double LiveRebalanceMs = 0.0;
	};

	FDominoHitCapture DominoHitCapture;
	TWeakObjectPtr<UWorld> ArmedDominoHitWorld;

	struct FFindWithinRebalanceProfile
	{
		FSwarmFindWithinStats Query;
		double DominoMs = 0.0;
		ESwarmPartId SlowestPart = ESwarmPartId::None;
		const FSwarmAssignStats* Slowest = nullptr;

		// 병렬 배정이 끝난 부위의 누적 통계를 더하고 Assign 경과 시간이 가장 긴 부위를 기억한다.
		void Add(ESwarmPartId PartId, const FSwarmAssignStats& Stats)
		{
			Query.Accumulate(Stats.FindWithin);
			DominoMs += Stats.Timings.DominoMs;
			if (!Slowest || Stats.Milliseconds > Slowest->Milliseconds)
			{
				SlowestPart = PartId;
				Slowest = &Stats;
			}
		}
	};

	// Label로 구분한 한 재분배의 병렬 배정 경과 시간과 워커별 합계, 실제 조회 및 캐시 후보 검사 횟수를 Output Log에 출력한다.
	void LogFindWithinProfile(const TCHAR* Label, double AssignmentWallMs, const FFindWithinRebalanceProfile& Profile)
	{
		const FSwarmFindWithinStats& Stats = Profile.Query;
		const uint64 TotalCycles = Stats.GetTotalCycles();
		const auto Ratio = [](double Numerator, double Denominator)
		{
			return Denominator > 0.0 ? Numerator / Denominator : 0.0;
		};
		const auto Percent = [&Ratio](double Numerator, double Denominator)
		{
			return 100.0 * Ratio(Numerator, Denominator);
		};
		const auto Ms = [](uint64 Cycles)
		{
			return FPlatformTime::ToMilliseconds64(Cycles);
		};

		UE_LOG(LogSwarmBossManager, Display,
			TEXT("[SwarmFindWithin] %s | Assign wall %.3f ms | Domino sum %.3f ms | FindWithin sum %.3f ms | Calls %lld"),
			Label, AssignmentWallMs, Profile.DominoMs, Ms(TotalCycles), Stats.Calls);
		if (Profile.Slowest)
		{
			const FSwarmAssignStats& Slow = *Profile.Slowest;
			UE_LOG(LogSwarmBossManager, Display,
				TEXT("[SwarmFindWithin] %s | Slowest Assign %s %.3f ms | Grid %.3f | Nearest %.3f | Domino %.3f | FindWithin %.3f"),
				Label, *UEnum::GetValueAsString(Profile.SlowestPart), Slow.Milliseconds, Slow.Timings.GridMs,
				Slow.Timings.FindNearestMs, Slow.Timings.DominoMs, Ms(Slow.FindWithin.GetTotalCycles()));
		}
		UE_LOG(LogSwarmBossManager, Display,
			TEXT("[SwarmFindWithin] %s | Setup %.3f ms (%.1f%%) | Scan (lookup+distance+collect) %.3f ms (%.1f%%) | Sort %.3f ms (%.1f%%) | Store %.3f ms (%.1f%%) | Temp release %.3f ms (%.1f%%)"),
			Label, Ms(Stats.SetupCycles), Percent(Stats.SetupCycles, TotalCycles), Ms(Stats.ScanCycles), Percent(Stats.ScanCycles, TotalCycles),
			Ms(Stats.SortCycles), Percent(Stats.SortCycles, TotalCycles), Ms(Stats.StoreCycles), Percent(Stats.StoreCycles, TotalCycles),
			Ms(Stats.ReleaseCycles), Percent(Stats.ReleaseCycles, TotalCycles));

		const int64 Empty = Stats.VisitedCells - Stats.OccupiedCells;
		UE_LOG(LogSwarmBossManager, Display,
			TEXT("[SwarmFindWithin] %s | Cells %lld (occupied %lld, empty %lld / %.1f%%) | cells/call %.2f | occupied/call %.2f"),
			Label, Stats.VisitedCells, Stats.OccupiedCells, Empty, Percent(Empty, Stats.VisitedCells),
			Ratio(Stats.VisitedCells, Stats.Calls), Ratio(Stats.OccupiedCells, Stats.Calls));
		UE_LOG(LogSwarmBossManager, Display,
			TEXT("[SwarmFindWithin] %s | Distance tests %lld (passed %lld / %.1f%%, rejected %lld) | tests/call %.2f | candidates/call %.2f | max %d | Sort calls %lld | Found/Out capacity growth %lld/%lld"),
			Label, Stats.DistanceChecks, Stats.FoundCandidates, Percent(Stats.FoundCandidates, Stats.DistanceChecks),
			Stats.DistanceChecks - Stats.FoundCandidates, Ratio(Stats.DistanceChecks, Stats.Calls),
			Ratio(Stats.FoundCandidates, Stats.Calls), Stats.MaxCandidates, Stats.Calls, Stats.FoundArrayGrowths, Stats.OutArrayGrowths);
		const int64 CacheHits = Stats.ReachableCalls - Stats.Calls;
		UE_LOG(LogSwarmBossManager, Display,
			TEXT("[SwarmFindWithin] %s | Reachable %lld (hit %lld / %.1f%%, miss %lld) | Examined %lld | Own %lld | Visited %lld | Direction %lld (%.1f%%) | Cost %lld | Enqueued %lld (%.1f%%) | Goal %lld"),
			Label, Stats.ReachableCalls, CacheHits, Percent(CacheHits, Stats.ReachableCalls), Stats.Calls,
			Stats.ExaminedCandidates, Stats.OwnTargetSkips, Stats.VisitedSkips, Stats.DirectionSkips,
			Percent(Stats.DirectionSkips, Stats.ExaminedCandidates), Stats.CostSkips, Stats.QueuedOwners,
			Percent(Stats.QueuedOwners, Stats.ExaminedCandidates), Stats.GoalEdges);
	}

	// 게임 콘솔에서 받은 플레이 월드를 우선 사용한다. 에디터 Output Log에서 호출하면 기본 PIE 인스턴스를 찾는다.
	UWorld* ResolveDominoHitWorld(UWorld* World)
	{
		if (World && World->IsGameWorld())
		{
			return World;
		}

		const FWorldContext* PlayContext = GEngine ? GEngine->GetWorldContextFromPIEInstance(0) : nullptr;
		return PlayContext ? PlayContext->World() : nullptr;
	}

	// 콘솔이 가리키는 플레이 월드의 이전 비교 기록을 비우고, 다음 피격으로 배정이 이뤄질 때 입력을 한 번 저장하도록 준비한다.
	void ArmDominoHitCapture(const TArray<FString>&, UWorld* World, FOutputDevice& Output)
	{
		World = ResolveDominoHitWorld(World);
		if (!World)
		{
			Output.Log(TEXT("[SwarmDominoHit] Run Swarm.Domino.CaptureHit in the active play session."));
			return;
		}

		DominoHitCapture = {};
		ArmedDominoHitWorld = World;
		Output.Log(TEXT("[SwarmDominoHit] Armed. Land a hit and wait for rebalance."));
	}

	// 저장된 부위 로컬 시작점·목표점으로 BFS, 사영 그리디, 두 A*를 같은 ParallelFor 조건에서 반복한다.
	// 경과 시간 중앙값, 방향 단계별 시도 횟수, 전체 확장 수와 배정 품질을 기록한다. 세부 조회 계측은 별도로 수집한다.
	void CompareCapturedDominoHit(const TArray<FString>&, UWorld* World, FOutputDevice& Output)
	{
		World = ResolveDominoHitWorld(World);
		const FDominoHitCapture& Capture = DominoHitCapture;
		if (!World || Capture.World.Get() != World || Capture.Parts.IsEmpty())
		{
			Output.Log(TEXT("[SwarmDominoHit] No capture is ready. Run Swarm.Domino.CaptureHit, land a hit and wait for rebalance."));
			return;
		}

		struct FPartResult
		{
			TArray<int32> TargetIndices;
			FSwarmAssignStats Stats;
			bool bSuccess = false;
		};
		struct FReplayMode
		{
			const TCHAR* Name;
			ESwarmDominoSearch Search;
		};
		constexpr FReplayMode Modes[] = {
			{TEXT("BFS"), ESwarmDominoSearch::BreadthFirst},
			{TEXT("Greedy"), ESwarmDominoSearch::ProjectionGreedy},
			{TEXT("AStar"), ESwarmDominoSearch::ProjectionAStar},
			{TEXT("AStarDirectional"), ESwarmDominoSearch::ProjectionAStarWithDirectionLimit},
		};
		struct FModeResult
		{
			TArray<double> AssignTimes;
			TArray<double> DominoSums;
			int32 LongBefore = 0;
			int32 LongAfter = 0;
			int64 Expanded = 0;
			int32 DirectionSearches[3] = {};
			double MoveTotal = 0.0;
		};
		constexpr int32 ModeCount = UE_ARRAY_COUNT(Modes);
		constexpr int32 Warmups = 3;
		constexpr int32 Samples = 21;
		TArray<FPartResult> Results;
		Results.SetNum(Capture.Parts.Num());
		// 캡처한 좌표와 설정으로 지정 모드의 부위별 배정을 실행한다. 세부 계측 여부는 재실행별로 명시한다.
		const auto RunAssignments = [&](ESwarmDominoSearch Search, bool bProfile)
		{
			ParallelFor(Results.Num(), [&Capture, &Results, Search, bProfile](int32 Index)
			{
				const FDominoHitPartInput& Part = Capture.Parts[Index];
				FPartResult& Result = Results[Index];
				FSwarmAssignSettings Settings = Part.Settings;
				Settings.DominoSearch = Search;
				Settings.bProfileFindWithin = bProfile;
				Result.bSuccess = FSwarmTargetAssigner::Assign(Part.Starts, Part.Targets, Settings,
					Result.TargetIndices, &Result.Stats);
			}, EParallelForFlags::Unbalanced);
		};
		FModeResult ModeResults[ModeCount];
		for (int32 Iteration = 0; Iteration < Warmups + Samples; ++Iteration)
		{
			for (int32 Pass = 0; Pass < ModeCount; ++Pass)
			{
				const int32 ModeIndex = (Iteration + Pass) % ModeCount;
				const FReplayMode Mode = Modes[ModeIndex];
				FModeResult& ModeResult = ModeResults[ModeIndex];
				const double Start = FPlatformTime::Seconds();
				{
					TRACE_CPUPROFILER_EVENT_SCOPE(Swarm_DominoHitAssign);
					RunAssignments(Mode.Search, false);
				}
				const double AssignMs = (FPlatformTime::Seconds() - Start) * 1000.0;

				double DominoSumMs = 0.0;
				for (int32 Index = 0; Index < Results.Num(); ++Index)
				{
					const FPartResult& Result = Results[Index];
					const FDominoHitPartInput& Part = Capture.Parts[Index];
				if (!Result.bSuccess || (Mode.Search == Part.Settings.DominoSearch
						&& Result.TargetIndices != Part.LiveTargetIndices))
					{
					Output.Log(TEXT("[SwarmDominoHit] Replay failed or differs from the live assignment."));
						return;
					}
					const FSwarmAssignStats& Stats = Result.Stats;
					DominoSumMs += Stats.Timings.DominoMs;
					if (Iteration == 0)
					{
						ModeResult.LongBefore += Stats.GreedyLongMoves;
						ModeResult.LongAfter += Stats.LongMoves;
						ModeResult.MoveTotal += Stats.AverageMove * Part.Starts.Num();
						ModeResult.Expanded += Stats.AStarPass.Expanded;
						for (int32 DirectionIndex = 0; DirectionIndex < UE_ARRAY_COUNT(Stats.DominoPasses); ++DirectionIndex)
						{
							const FSwarmDominoPassStats& DirectionPass = Stats.DominoPasses[DirectionIndex];
							ModeResult.Expanded += DirectionPass.Expanded;
							ModeResult.DirectionSearches[DirectionIndex] += DirectionPass.Searches;
						}
						ModeResult.DirectionSearches[2] += Stats.AStarPass.Searches;
					}
				}

				if (Iteration >= Warmups)
				{
					ModeResult.AssignTimes.Add(AssignMs);
					ModeResult.DominoSums.Add(DominoSumMs);
				}
			}
		}

		TMap<ESwarmPartId, int32> RemovedByPart;
		for (const TPair<ESwarmPartId, int32>& Removed : Capture.RemovedParticles)
		{
			++RemovedByPart.FindOrAdd(Removed.Key);
		}
		for (const auto& Pair : RemovedByPart)
		{
		Output.Logf(TEXT("[SwarmDominoHit] Hit %s: %d"),
				*UEnum::GetValueAsString(Pair.Key), Pair.Value);
		}
	Output.Logf(TEXT("[SwarmDominoHit] live rebalance %.3f ms, %d removed, %d assigned parts, %d samples per mode"),
			Capture.LiveRebalanceMs, Capture.RemovedParticles.Num(), Capture.Parts.Num(), Samples);
		for (int32 ModeIndex = 0; ModeIndex < ModeCount; ++ModeIndex)
		{
			FModeResult& Result = ModeResults[ModeIndex];
			Result.AssignTimes.Sort();
			Result.DominoSums.Sort();
		Output.Logf(
				TEXT("[SwarmDominoHit] %s | Assign wall %.3f ms | Domino sum %.3f ms | Long %d -> %d | Expanded %lld | Total move %.1f cm | Searches 60/90/free %d/%d/%d"),
				Modes[ModeIndex].Name, Result.AssignTimes[Samples / 2], Result.DominoSums[Samples / 2],
				Result.LongBefore, Result.LongAfter, Result.Expanded, Result.MoveTotal,
				Result.DirectionSearches[0], Result.DirectionSearches[1], Result.DirectionSearches[2]);
		}

		if (CVarSwarmFindWithinStats.GetValueOnGameThread() != 0)
		{
			for (const FReplayMode& Mode : Modes)
			{
				const double Start = FPlatformTime::Seconds();
				RunAssignments(Mode.Search, true);
				const double AssignmentMs = (FPlatformTime::Seconds() - Start) * 1000.0;
				FFindWithinRebalanceProfile Profile;
				for (int32 Index = 0; Index < Results.Num(); ++Index)
				{
					if (!Results[Index].bSuccess)
					{
						UE_LOG(LogSwarmBossManager, Warning, TEXT("[SwarmFindWithin] %s diagnostic replay failed."), Mode.Name);
						return;
					}
					Profile.Add(Capture.Parts[Index].PartId, Results[Index].Stats);
				}
				const FString Label = FString::Printf(TEXT("Replay %s (profiled sample)"), Mode.Name);
				LogFindWithinProfile(*Label, AssignmentMs, Profile);
			}
		}
	}

	FAutoConsoleCommand ArmDominoHitCaptureCommand(TEXT("Swarm.Domino.CaptureHit"),
		TEXT("Clear the previous capture and arm the next hit that triggers reassignment in the active play session."),
		FConsoleCommandWithWorldArgsAndOutputDeviceDelegate::CreateStatic(&ArmDominoHitCapture));
	FAutoConsoleCommand CompareDominoHitCommand(TEXT("Swarm.Domino.CompareHit"),
		TEXT("Compare BFS, projection greedy, and projection A* with and without direction limits on the captured hit."),
		FConsoleCommandWithWorldArgsAndOutputDeviceDelegate::CreateStatic(&CompareCapturedDominoHit));
#endif

	// TotalCount를 Definition.Parts의 AllocationWeight 비율로 나눈 부위별 구체 수를 반환한다.
	// 각 부위는 TotalCount × 가중치 / 가중치 합을 정수로 버림한 수를 받고, 버림으로 남은 수는 RemainderPartId 부위에 더한다.
	// 가중치 합이 0보다 크고 RemainderPartId가 Parts 안에 있다는 검증을 마친 데이터만 전달해야 한다.
	TMap<ESwarmPartId, int32> AllocatePartCounts(const USwarmFormDefinition& Definition, int32 TotalCount)
	{
		int64 WeightSum = 0;

		for (const FSwarmPartDefinition& Part : Definition.Parts)
		{
			WeightSum += Part.AllocationWeight;
		}

		TMap<ESwarmPartId, int32> Counts;
		int32 AllocatedCount = 0;

		for (const FSwarmPartDefinition& Part : Definition.Parts)
		{
			const int32 Count = static_cast<int32>(static_cast<int64>(TotalCount) * Part.AllocationWeight / WeightSum);
			Counts.Add(Part.PartId, Count);
			AllocatedCount += Count;
		}

		Counts.FindChecked(Definition.RemainderPartId) += TotalCount - AllocatedCount;

		return Counts;
	}

	// Part의 최초 배치와 남은 유효점에서 TargetCount개의 부위 ISM 로컬 목표와 도형 반크기를 OutTargets에 담는다.
	// 개수가 같으면 최초 배치를 쓰고, 달라지면 새 경계 안에서 최초 배치에 쓴 점을 우선한다.
	// 점을 옮기지 않아 최소 간격이 유지된다. 샘플링한 범위를 벗어나거나 필요한 개수를 채울 수 없으면 false를 반환한다.
	bool TryReuseInitialTargets(const FSwarmPart& Part, int32 TargetCount, FSwarmSamplingResult& OutTargets)
	{
		const FSwarmSamplingResult& InitialTargets = Part.InitialTargets;
		const int32 InitialCount = InitialTargets.Points.Num();
		if (!InitialTargets.bSuccess || TargetCount > InitialCount + InitialTargets.UnusedPoints.Num())
		{
			return false;
		}

		if (TargetCount == InitialCount)
		{
			OutTargets.Points = InitialTargets.Points;
			OutTargets.HalfExtents = InitialTargets.HalfExtents;
			OutTargets.MinimumDistance = InitialTargets.MinimumDistance;
			OutTargets.bSuccess = true;
			return true;
		}

		if (TargetCount <= 1)
		{
			return false;
		}

		// 최초 샘플링 때의 확장을 제외하고 V ∝ N, 길이 ∝ ∛V를 적용해 새 기본 경계를 구한다.
		const double SizeRatio = FMath::Pow(double(TargetCount) / InitialCount, 1.0 / 3.0);
		const FVector HalfExtents = InitialTargets.HalfExtents * (SizeRatio / (1.0 + InitialTargets.ExpansionRatio));
		if (SizeRatio > 1.0 + InitialTargets.ExpansionRatio)
		{
			return false;
		}

		OutTargets.Points.Reserve(TargetCount);

		const TConstArrayView<FVector> InitialPointLists[] = {InitialTargets.Points, InitialTargets.UnusedPoints};
		for (TConstArrayView<FVector> Points : InitialPointLists)
		{
			for (const FVector& Point : Points)
			{
				if (!FSwarmShapeSampler::Contains(Point, Part.SamplingSettings.Shape, HalfExtents))
				{
					continue;
				}

				OutTargets.Points.Add(Point);
				if (OutTargets.Points.Num() == TargetCount)
				{
					OutTargets.HalfExtents = HalfExtents;
					OutTargets.MinimumDistance = InitialTargets.MinimumDistance;
					OutTargets.bSuccess = true;
					return true;
				}
			}
		}

		return false;
	}

	// 도형 중심 기준 좌표로 Anchor 비율이 가리키는 경계 위 점을 반환한다. Anchor 각 축에 HalfExtents를 곱한다.
	// 구형은 HalfExtents.X가 반지름이며, 비율 점이 구 밖에 있으면 같은 방향의 구 표면으로 당긴다.
	FVector GetAnchorPoint(ESwarmPrimitive Shape, const FVector& Anchor, const FVector& HalfExtents)
	{
		FVector Point = Anchor * HalfExtents;

		if (Shape == ESwarmPrimitive::Sphere && Point.SizeSquared() > FMath::Square(HalfExtents.X))
		{
			Point = Point.GetSafeNormal() * HalfExtents.X;
		}

		return Point;
	}

	// Anchor가 놓인 면의 바깥 방향 단위 벡터를 반환한다. Gap과 구체 돌출 거리를 이 방향으로 띄운다.
	// 박스는 비율이 ±1인 축들이 면을 정한다(모서리면 그 축들의 합 방향). 면 위가 아니거나 구형이면 중심에서 Anchor로 향하는 방향이다.
	// Anchor가 0이면 방향이 없으므로 0 벡터를 반환해 띄우지 않는다.
	FVector GetAnchorNormal(ESwarmPrimitive Shape, const FVector& Anchor)
	{
		if (Shape == ESwarmPrimitive::Box)
		{
			FVector FaceNormal = FVector::ZeroVector;

			for (int32 Axis = 0; Axis < 3; ++Axis)
			{
				if (FMath::Abs(Anchor[Axis]) >= 1.0 - KINDA_SMALL_NUMBER)
				{
					FaceNormal[Axis] = FMath::Sign(Anchor[Axis]);
				}
			}

			if (!FaceNormal.IsNearlyZero())
			{
				return FaceNormal.GetSafeNormal();
			}
		}

		return Anchor.GetSafeNormal();
	}

	// 부모 ISM 기준 좌표로 자식 부위 중심 위치를 계산한다.
	// 부모 연결점에서 면 바깥 방향으로 (Gap + 두 부위의 구체 반지름)만큼 띄운 점에 자식 연결점을 맞춘다.
	// 반지름을 더하는 이유는 도형 경계가 구체 중심 허용 영역이라 구체가 반지름만큼 밖으로 튀어나오기 때문이다.
	FVector ComputeChildLocation(const FSwarmPartDefinition& Child, const FVector& ChildHalfExtents, double ChildRadius,
		ESwarmPrimitive ParentShape, const FVector& ParentHalfExtents, double ParentRadius)
	{
		const FVector ParentPoint = GetAnchorPoint(ParentShape, Child.ParentAnchor, ParentHalfExtents);
		const FVector Normal = GetAnchorNormal(ParentShape, Child.ParentAnchor);
		const FVector ChildPoint = Child.RelativeRotation.RotateVector(
			GetAnchorPoint(Child.Shape, Child.ChildAnchor, ChildHalfExtents));

		return ParentPoint + Normal * (Child.Gap + ParentRadius + ChildRadius) - ChildPoint;
	}

	// 자식 부위 로컬에서 관절 피벗 점. ChildAnchor에서 X·Y를 0으로 둔 (0, 0, ChildAnchor.Z) 비율이다.
	// 거인 부위는 모두 자기 Z축 방향으로 길고 위·아래 끝에서 이어지므로, 팔처럼 옆면 위 모서리(0, ±1, 1)로 붙어도
	// 실제 관절처럼 윗면 가운데에서 돈다(사용자 결정, 2026-11-17). 검은 관절 없이 통째로 움직이므로 해당 없다.
	// 위치 계산은 GetAnchorPoint()와 같다. 구에서는 구 밖으로 나간 점만 표면으로 당기며 안쪽 점은 그대로 둔다.
	FVector GetPivotPoint(const FSwarmPartDefinition& Definition, const FVector& HalfExtents)
	{
		return GetAnchorPoint(Definition.Shape, FVector(0.0, 0.0, Definition.ChildAnchor.Z), HalfExtents);
	}

	// 부모 ISM 기준 자식 ISM의 상대 변환. 기본 위치 P0(ComputeChildLocation)·기본 회전 R0(RelativeRotation)에서
	// 피벗 J = P0 + R0·피벗점을 중심으로 Pose만큼 돌린다: 위치 = J + Pose·(P0 - J), 회전 = Pose * R0.
	// FQuat 곱 A * B는 B를 먼저 적용하므로 Pose * R0는 기본 회전 뒤에 부모 축 기준 자세를 더한 것이다. Pose가 회전 없음이면 기본 배치와 같다.
	FTransform ComputeChildRelativeTransform(const FSwarmPartDefinition& Child, const FVector& ChildHalfExtents,
		double ChildRadius, ESwarmPrimitive ParentShape, const FVector& ParentHalfExtents, double ParentRadius,
		const FQuat& Pose)
	{
		const FVector RestLocation = ComputeChildLocation(Child, ChildHalfExtents, ChildRadius, ParentShape,
			ParentHalfExtents, ParentRadius);
		const FQuat RestRotation = Child.RelativeRotation.Quaternion();
		const FVector Pivot = RestLocation + RestRotation.RotateVector(GetPivotPoint(Child, ChildHalfExtents));

		return FTransform(Pose * RestRotation, Pivot + Pose.RotateVector(RestLocation - Pivot));
	}

	// 자세가 쓸 수 있는 회전인지(NaN·무한대가 아니고 정규화할 수 있는지) 확인한다.
	bool IsValidPose(const FQuat& Pose)
	{
		return !Pose.ContainsNaN() && FMath::IsFinite(Pose.X) && FMath::IsFinite(Pose.Y) && FMath::IsFinite(Pose.Z)
			&& FMath::IsFinite(Pose.W) && Pose.SizeSquared() > UE_SMALL_NUMBER;
	}

	// 부위 기준 → 루트 기준 변환 PartToRoot로 놓인 부위가 차지하는 가장 낮은 Z(루트 기준)를 반환한다.
	// 도형 경계는 구체 중심 허용 영역이므로, 경계의 가장 낮은 점에서 구체 반지름만큼 더 내려간 곳이 구체 표면의 바닥이다.
	// 박스는 회전을 반영한 8개 꼭짓점 중 가장 낮은 점, 구는 중심에서 반지름만큼 아래 점을 경계의 바닥으로 쓴다.
	double GetLowestZ(ESwarmPrimitive Shape, const FVector& HalfExtents, double ParticleRadius, const FTransform& PartToRoot)
	{
		if (Shape == ESwarmPrimitive::Sphere)
		{
			return PartToRoot.GetLocation().Z - HalfExtents.X - ParticleRadius;
		}

		double LowestZ = TNumericLimits<double>::Max();

		for (int32 Corner = 0; Corner < 8; ++Corner)
		{
			const FVector Sign((Corner & 1) ? 1.0 : -1.0, (Corner & 2) ? 1.0 : -1.0, (Corner & 4) ? 1.0 : -1.0);
			LowestZ = FMath::Min(LowestZ, PartToRoot.TransformPosition(Sign * HalfExtents).Z);
		}

		return LowestZ - ParticleRadius;
	}
}

// 부위 ISM을 붙일 루트와 구체 메시, 점프 공격 재생 컴포넌트를 준비한다. 방향 추적 Tick은 Play 시작 후 켠다.
// 부위별 ISM은 생성자에서 만들지 않고 GenerateInitialParts()가 FormDefinition의 부위 목록에 맞춰 만든다.
ASwarmBossManager::ASwarmBossManager()
{
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = false;

	USceneComponent* BossRoot = CreateDefaultSubobject<USceneComponent>(TEXT("BossRoot"));
	SetRootComponent(BossRoot);
	AnimationComponent = CreateDefaultSubobject<USwarmBossAnimationComponent>(TEXT("SwarmAnimation"));

	static ConstructorHelpers::FObjectFinder<UStaticMesh> Sphere(TEXT("/Engine/BasicShapes/Sphere.Sphere"));

	if (Sphere.Succeeded())
	{
		SphereMesh = Sphere.Object;
	}
}

// 부위별 샘플링 시드. 샘플러 기본 시드에 PartId마다 다른 값을 더해, 도형·비율·개수가 같은 좌우 부위도 서로 다른 배치가 나오게 한다.
// 같은 부위는 항상 같은 시드를 사용해 샘플링 설정이 같으면 같은 배치를 재현한다.
int32 ASwarmBossManager::GetPartSamplingSeed(ESwarmPartId PartId)
{
	return int32(uint32(FSwarmSamplingSettings().Seed) + uint32(PartId) * 7919u);
}

// PartId 부위의 ISM을 반환한다. 아직 생성하지 않았거나 마지막 생성 데이터에 없는 부위이면 nullptr를 반환한다.
UInstancedStaticMeshComponent* ASwarmBossManager::GetPartInstances(ESwarmPartId PartId) const
{
	const FSwarmPart* Part = Parts.Find(PartId);

	return Part ? Part->Instances.Get() : nullptr;
}

// Definition의 부위 목록과 Parts의 ISM 구성을 일치시킨다.
// 목록에 없는 부위의 ISM은 파괴하고 Parts에서 제거하며, 목록에 새로 생긴 부위는 루트에 붙인 ISM을 만들어 등록한다.
// 새 부위 ISM은 렌더링에 사용하며 등록하기 전에 충돌과 겹침 이벤트를 끈다.
// 이미 있는 부위의 ISM은 재사용한다. 인스턴스와 대응표는 비우지 않으므로 호출 직후 InitializeParticles()로 다시 채워야 한다.
void ASwarmBossManager::SyncPartInstances(const USwarmFormDefinition& Definition)
{
	TSet<ESwarmPartId> DefinedPartIds;

	for (const FSwarmPartDefinition& PartDefinition : Definition.Parts)
	{
		DefinedPartIds.Add(PartDefinition.PartId);
	}

	for (auto It = Parts.CreateIterator(); It; ++It)
	{
		if (DefinedPartIds.Contains(It.Key()))
		{
			continue;
		}

		if (IsValid(It.Value().Instances))
		{
			It.Value().Instances->DestroyComponent();
		}

		It.RemoveCurrent();
	}

	for (const ESwarmPartId PartId : DefinedPartIds)
	{
		FSwarmPart& Part = Parts.FindOrAdd(PartId);

		if (IsValid(Part.Instances))
		{
			continue;
		}

		// 컴포넌트 이름은 "부위명Instances"(예: TorsoInstances)이며, 파괴 직후 같은 이름이 남아 있으면 번호를 붙인다.
		const FString BaseName = StaticEnum<ESwarmPartId>()->GetNameStringByValue(static_cast<int64>(PartId)) + TEXT("Instances");
		FName ComponentName(*BaseName);

		if (StaticFindObjectFast(nullptr, this, ComponentName))
		{
			ComponentName = MakeUniqueObjectName(this, UInstancedStaticMeshComponent::StaticClass(), ComponentName);
		}

		UInstancedStaticMeshComponent* Instances = NewObject<UInstancedStaticMeshComponent>(this, ComponentName);

		Instances->SetupAttachment(GetRootComponent());
		Instances->SetMobility(EComponentMobility::Movable);
		Instances->SetCanEverAffectNavigation(false);
		Instances->SetGenerateOverlapEvents(false);
		Instances->SetCollisionProfileName(TEXT("NoCollision"));
		Instances->SetStaticMesh(SphereMesh);
		Instances->RegisterComponent();
		AddInstanceComponent(Instances);

		Part.Instances = Instances;
	}

	// 부모가 바뀐 경우 일시적인 순환 부착을 피하려고 모든 부위 ISM을 먼저 루트에 붙인 뒤 데이터의 부모 ISM에 다시 붙인다.
	// 최상위 부위는 Manager 루트에, 나머지는 부모 부위 ISM에 붙여 부모가 움직이거나 회전하면 자식이 따라가게 한다.
	for (TPair<ESwarmPartId, FSwarmPart>& Pair : Parts)
	{
		if (Pair.Value.Instances->GetAttachParent() != GetRootComponent())
		{
			Pair.Value.Instances->AttachToComponent(GetRootComponent(), FAttachmentTransformRules::KeepRelativeTransform);
		}
	}

	for (const FSwarmPartDefinition& PartDefinition : Definition.Parts)
	{
		FSwarmPart& Part = Parts.FindChecked(PartDefinition.PartId);
		Part.Definition = PartDefinition;

		if (PartDefinition.ParentPartId != ESwarmPartId::None)
		{
			Part.Instances->AttachToComponent(Parts.FindChecked(PartDefinition.ParentPartId).Instances,
				FAttachmentTransformRules::KeepRelativeTransform);
		}
	}
}

// 기록한 새 반크기 또는 현재 반크기로 각 부위의 부모 기준 Transform을 계산해 Placement에 기록한다.
// 기본 도형으로 바닥 높이를 구하고 몸통 숙임과 다리 역회전을 적용한다. PoseOverride가 있으면 몸통과 양팔에 그 자세를 사용한다.
// ISM과 저장된 부위 자세는 바꾸지 않는다.
void ASwarmBossManager::CalculatePartRelativeTransforms(FRebalancePlacement& Placement, const FSwarmJumpAttackPose* PoseOverride) const
{
	const auto GetHalfExtents = [&Placement](const FSwarmPart& Part)
	{
		const FVector* NewHalfExtents = Placement.HalfExtents.Find(Part.Definition.PartId);
		return NewHalfExtents ? *NewHalfExtents : Part.HalfExtents;
	};

	FQuat TorsoLean = FQuat::Identity;
	FVector HipCenter = FVector::ZeroVector;
	const float LeanDegrees = PoseOverride ? FRotator::NormalizeAxis(PoseOverride->TorsoLeanDegrees) : TorsoLeanDegrees;
	const auto ComputeRelative = [this, &GetHalfExtents, &TorsoLean, PoseOverride](const FSwarmPart& Part, bool bWithPose)
	{
		const FSwarmPartDefinition& Definition = Part.Definition;
		if (Definition.ParentPartId == ESwarmPartId::None)
		{
			return FTransform(Definition.RelativeRotation.Quaternion());
		}

		const FSwarmPart& Parent = Parts.FindChecked(Definition.ParentPartId);
		FQuat Pose = bWithPose ? Part.Pose : FQuat::Identity;

		if (bWithPose && PoseOverride && Definition.PartId == ESwarmPartId::LeftArm)
		{
			Pose = PoseOverride->LeftArmRotation.Quaternion();
		}
		else if (bWithPose && PoseOverride && Definition.PartId == ESwarmPartId::RightArm)
		{
			Pose = PoseOverride->RightArmRotation.Quaternion();
		}
		else if (bWithPose && Definition.ParentPartId == ESwarmPartId::Torso
			&& (Definition.PartId == ESwarmPartId::LeftLeg || Definition.PartId == ESwarmPartId::RightLeg))
		{
			Pose = TorsoLean.Inverse() * Pose;
		}

		return ComputeChildRelativeTransform(Definition, GetHalfExtents(Part), Part.SamplingSettings.ParticleRadius,
			Parent.Definition.Shape, GetHalfExtents(Parent), Parent.SamplingSettings.ParticleRadius, Pose);
	};

	if (LeanDegrees != 0.0f)
	{
		const FSwarmPart& LeftLeg = Parts.FindChecked(ESwarmPartId::LeftLeg);
		const FSwarmPart& RightLeg = Parts.FindChecked(ESwarmPartId::RightLeg);
		const FVector LeftHip = ComputeRelative(LeftLeg, /*bWithPose=*/false).TransformPosition(
			GetPivotPoint(LeftLeg.Definition, GetHalfExtents(LeftLeg)));
		const FVector RightHip = ComputeRelative(RightLeg, /*bWithPose=*/false).TransformPosition(
			GetPivotPoint(RightLeg.Definition, GetHalfExtents(RightLeg)));

		const FVector HipAxis = (RightHip - LeftHip).GetSafeNormal();
		if (!HipAxis.IsZero())
		{
			HipCenter = (LeftHip + RightHip) * 0.5;
			TorsoLean = FQuat(HipAxis, FMath::DegreesToRadians(LeanDegrees));
		}
	}

	TMap<ESwarmPartId, FTransform> RestToRoot;
	TFunction<FTransform(ESwarmPartId)> GetRestToRoot = [&](ESwarmPartId PartId) -> FTransform
	{
		if (const FTransform* Cached = RestToRoot.Find(PartId))
		{
			return *Cached;
		}

		const FSwarmPart& Part = Parts.FindChecked(PartId);
		const FTransform Relative = ComputeRelative(Part, /*bWithPose=*/false);
		const FTransform ToRoot = Part.Definition.ParentPartId == ESwarmPartId::None
			? Relative : Relative * GetRestToRoot(Part.Definition.ParentPartId);
		RestToRoot.Add(PartId, ToRoot);
		return ToRoot;
	};

	double LowestZ = TNumericLimits<double>::Max();
	for (const TPair<ESwarmPartId, FSwarmPart>& Pair : Parts)
	{
		const FSwarmPart& Part = Pair.Value;
		const FVector HalfExtents = GetHalfExtents(Part);
		if (HalfExtents.IsZero())
		{
			continue;
		}

		LowestZ = FMath::Min(LowestZ, GetLowestZ(Part.Definition.Shape, HalfExtents,
			Part.SamplingSettings.ParticleRadius, GetRestToRoot(Pair.Key)));
	}

	for (const TPair<ESwarmPartId, FSwarmPart>& Pair : Parts)
	{
		const FSwarmPart& Part = Pair.Value;
		FTransform Relative = ComputeRelative(Part, /*bWithPose=*/true);
		Relative.SetScale3D(Part.Instances->GetRelativeScale3D());

		if (Part.Definition.ParentPartId == ESwarmPartId::None && LowestZ < TNumericLimits<double>::Max())
		{
			Relative.SetLocation(FVector(0.0, 0.0, -LowestZ));
		}

		if (Pair.Key == ESwarmPartId::Torso && LeanDegrees != 0.0f)
		{
			const FQuat RestRotation = Relative.GetRotation();
			const FVector HipCorrection = HipCenter - TorsoLean.RotateVector(HipCenter);
			Relative.AddToTranslation(RestRotation.RotateVector(HipCorrection));
			Relative.SetRotation(RestRotation * TorsoLean);
		}

		Placement.RelativeTransforms.Add(Pair.Key, Relative);
	}
}

// Placement에 계산된 PartId의 상대 Transform을 부모 계층을 따라 RootWorld까지 합성한다.
// 같은 루트를 쓰는 배치에서 다시 쓸 수 있게 계산 결과를 Placement.WorldTransforms에 저장한다.
FTransform ASwarmBossManager::CalculatePartWorldTransform(ESwarmPartId PartId, const FTransform& RootWorld,
	FRebalancePlacement& Placement) const
{
	if (const FTransform* Cached = Placement.WorldTransforms.Find(PartId))
	{
		return *Cached;
	}

	const ESwarmPartId ParentId = Parts.FindChecked(PartId).Definition.ParentPartId;
	const FTransform ParentWorld = ParentId == ESwarmPartId::None
		? RootWorld : CalculatePartWorldTransform(ParentId, RootWorld, Placement);
	const FTransform WorldTransform = Placement.RelativeTransforms.FindChecked(PartId) * ParentWorld;
	Placement.WorldTransforms.Add(PartId, WorldTransform);
	return WorldTransform;
}

// 현재 자세와 기록한 새 부위 크기로 최종 상대·월드 Transform을 계산한다.
// 현재 ISM과 비교해 구체의 월드 위치 보정이 필요한 부위와 변경 전 Transform을 Placement에 기록한다.
void ASwarmBossManager::CalculatePartPlacement(FRebalancePlacement& Placement) const
{
	CalculatePartRelativeTransforms(Placement);
	const FTransform RootWorld = GetRootComponent()->GetComponentTransform();

	for (const TPair<ESwarmPartId, FSwarmPart>& Pair : Parts)
	{
		const FTransform& PreviousWorld = Pair.Value.Instances->GetComponentTransform();
		Placement.PreviousWorldTransforms.Add(Pair.Key, PreviousWorld);
		if (!CalculatePartWorldTransform(Pair.Key, RootWorld, Placement).Equals(PreviousWorld, UE_SMALL_NUMBER))
		{
			Placement.MovedParts.Add(Pair.Key);
		}
	}
}

// 현재 부위 크기와 착지 키로 양손 중심의 수평 중점을 예측한다. LandingRotation으로 착지할 때 그 중점이
// 월드 TargetLocation의 XY에 오도록 Actor 위치를 OutLandingLocation에 기록한다. 평지 기준으로 Actor의 현재 Z를 유지한다.
// 필요한 부위나 위치·회전 값이 유효하지 않으면 false를 반환하며 Actor, ISM과 출력값을 변경하지 않는다.
bool ASwarmBossManager::CalculateJumpLandingLocation(const FVector& TargetLocation, const FRotator& LandingRotation,
	FVector& OutLandingLocation) const
{
	if (TargetLocation.ContainsNaN() || LandingRotation.ContainsNaN() || !HasJumpAttackParts()
		|| !IsValid(GetPartInstances(ESwarmPartId::LeftHand)) || !IsValid(GetPartInstances(ESwarmPartId::RightHand)))
	{
		return false;
	}

	const FSwarmJumpAttackPose& LandingPose = AnimationComponent->GetLandingPose();
	if (!FMath::IsFinite(LandingPose.TorsoLeanDegrees) || LandingPose.LeftArmRotation.ContainsNaN()
		|| LandingPose.RightArmRotation.ContainsNaN())
	{
		return false;
	}

	FRebalancePlacement Placement;
	CalculatePartRelativeTransforms(Placement, &LandingPose);

	const FTransform RootAtOrigin(LandingRotation, FVector::ZeroVector, GetRootComponent()->GetComponentScale());
	const FVector LeftHandOffset = CalculatePartWorldTransform(ESwarmPartId::LeftHand, RootAtOrigin, Placement).GetLocation();
	const FVector RightHandOffset = CalculatePartWorldTransform(ESwarmPartId::RightHand, RootAtOrigin, Placement).GetLocation();
	const FVector HandsOffset = (LeftHandOffset + RightHandOffset) * 0.5;

	FVector LandingLocation = TargetLocation - HandsOffset;
	LandingLocation.Z = GetActorLocation().Z;
	if (LandingLocation.ContainsNaN())
	{
		return false;
	}

	OutLandingLocation = LandingLocation;
	return true;
}

// Placement에 기록된 반크기로 부위 데이터를 갱신하고, 부모 부위 기준의 최종 위치와 회전을 각 ISM에 적용한다.
void ASwarmBossManager::ApplyPartTransforms(const FRebalancePlacement& Placement)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(Swarm_ApplyPlacement);

	for (TPair<ESwarmPartId, FSwarmPart>& Pair : Parts)
	{
		FSwarmPart& Part = Pair.Value;
		if (const FVector* HalfExtents = Placement.HalfExtents.Find(Pair.Key))
		{
			Part.HalfExtents = *HalfExtents;
		}

		const FTransform& Relative = Placement.RelativeTransforms.FindChecked(Pair.Key);
		Part.Instances->SetRelativeLocationAndRotation(Relative.GetLocation(), Relative.GetRotation());
	}
}

// 구체 상태를 ParticleId 순서로 복사한 뒤, 현재 월드 위치를 최종 소속 부위의 계획된 로컬 좌표로 환산한다.
// Destinations에 들어 있는 ParticleId만 소속을 바꾼다. 실제 인스턴스와 저장소는 아직 변경하지 않는다.
bool ASwarmBossManager::PrepareRebalanceParticles(FRebalancePlacement& Placement,
	const TMap<int32, ESwarmPartId>& Destinations) const
{
	for (const TPair<ESwarmPartId, FSwarmPart>& Pair : Parts)
	{
		const FSwarmPart& Part = Pair.Value;
		if (!IsValid(Part.Instances) || Part.Instances->GetInstanceCount() != Part.InstanceToParticle.Num())
		{
			return false;
		}
	}

	Placement.Particles = ParticleStore.GetParticles();
	for (int32 ParticleId = 0; ParticleId < Placement.Particles.Num(); ++ParticleId)
	{
		FSwarmParticle& Particle = Placement.Particles[ParticleId];
		if (!Particle.bActive)
		{
			continue;
		}

		const FSwarmPart& SourcePart = Parts.FindChecked(Particle.PartId);
		if (!SourcePart.InstanceToParticle.IsValidIndex(Particle.InstanceIndex)
			|| SourcePart.InstanceToParticle[Particle.InstanceIndex] != ParticleId)
		{
			return false;
		}

		const ESwarmPartId SourceId = Particle.PartId;
		const ESwarmPartId* Destination = Destinations.Find(ParticleId);
		const bool bSourceMoved = Placement.MovedParts.Contains(SourceId);
		if (!Destination && !bSourceMoved)
		{
			continue;
		}

		const FTransform& SourceWorld = SourcePart.Instances->GetComponentTransform();
		Particle.PartId = Destination ? *Destination : Particle.PartId;
		const FTransform& DestinationWorld = Placement.WorldTransforms.FindChecked(Particle.PartId);
		if (DestinationWorld.GetScale3D().GetAbsMin() <= UE_SMALL_NUMBER)
		{
			return false;
		}

		const FVector WorldPosition = SourceWorld.TransformPosition(Particle.LocalPosition);
		if (Destination)
		{
			const FTransform& NextSourceWorld = Placement.WorldTransforms.FindChecked(SourceId);
			const FVector WorldTarget = NextSourceWorld.TransformPosition(Particle.TargetLocalPosition);
			Particle.TargetLocalPosition = WorldPosition.Equals(WorldTarget, UE_SMALL_NUMBER)
				? DestinationWorld.InverseTransformPosition(WorldPosition)
				: DestinationWorld.InverseTransformPosition(WorldTarget);
		}

		Particle.LocalPosition = DestinationWorld.InverseTransformPosition(WorldPosition);
		if (Particle.LocalPosition == Particle.TargetLocalPosition)
		{
			Particle.RemainingMoveTime = 0.0f;
		}
		else if (bSourceMoved)
		{
			Particle.RemainingMoveTime = ReconstructionDuration;
		}
	}
	return true;
}

// 부위의 최종 관절 배치를 바로 적용한다. 월드 위치 보존이 필요한 직접 호출은 보간 시간을 진행시키지 않고 동기화한다.
void ASwarmBossManager::ApplyPartPlacement(bool bPreserveParticleWorldPositions)
{
	FRebalancePlacement Placement;
	CalculatePartPlacement(Placement);
	if (!bPreserveParticleWorldPositions)
	{
		ApplyPartTransforms(Placement);
		return;
	}

	if (PrepareRebalanceParticles(Placement, {}))
	{
		UpdateParticleMovement(0.0f, &Placement);
	}
}

// Play 시작 시 보스 루트를 이동 가능하게 하고 형태 데이터의 부위를 생성한다.
// 미리보기가 켜져 있으면 착지 자세를 적용하며, 생성한 보스는 대기 중 방향 추적을 위해 Tick을 유지한다.
void ASwarmBossManager::BeginPlay()
{
	Super::BeginPlay();

	GetRootComponent()->SetMobility(EComponentMobility::Movable);

	if (GenerateInitialParts() && bPreviewLandingPose)
	{
		ApplyLandingPosePreview();
	}

	SetActorTickEnabled(!Parts.IsEmpty());
}

// 점프 공격의 착지 키를 정지 상태에서 적용한다. Actor 위치와 구체 로컬 좌표는 유지한다.
void ASwarmBossManager::ApplyLandingPosePreview()
{
	const FSwarmJumpAttackPose& LandingPose = AnimationComponent->GetLandingPose();
	if (!HasJumpAttackParts() || !FMath::IsFinite(LandingPose.TorsoLeanDegrees)
		|| LandingPose.LeftArmRotation.ContainsNaN() || LandingPose.RightArmRotation.ContainsNaN())
	{
		UE_LOG(LogSwarmBossManager, Warning, TEXT("Landing preview on %s requires both arms and legs attached to the torso and finite rotation values."), *GetName());
		return;
	}

	ApplyJumpAttackPose(LandingPose);
}

// 점프 공격의 숙임과 팔 회전을 적용할 양팔·양다리가 모두 생성됐고, 몸통 ISM에 직접 달려 있는지 확인한다.
bool ASwarmBossManager::HasJumpAttackParts() const
{
	for (const ESwarmPartId PartId : {ESwarmPartId::LeftLeg, ESwarmPartId::RightLeg,
		ESwarmPartId::LeftArm, ESwarmPartId::RightArm})
	{
		const FSwarmPart* Part = Parts.Find(PartId);
		if (!Part || Part->Definition.ParentPartId != ESwarmPartId::Torso || !IsValid(Part->Instances))
		{
			return false;
		}
	}

	return IsValid(GetPartInstances(ESwarmPartId::Torso));
}

// ViewingPlayer의 Pawn 위치를 한 번 읽고, 그 지점에 양손이 닿는 Actor 착지점과 공격 Yaw를 확정한다.
// 유효한 목표·부위가 없거나 재생 중이거나 착지점이 목표 반대쪽이면 false를 반환한다.
bool ASwarmBossManager::StartJumpAttack(APlayerController* ViewingPlayer)
{
	const APawn* TargetPawn = IsValid(ViewingPlayer) ? ViewingPlayer->GetPawn() : nullptr;
	if (AnimationComponent->IsPlaying() || !IsValid(TargetPawn))
	{
		return false;
	}

	const FVector StartLocation = GetActorLocation();
	const FVector TargetLocation = TargetPawn->GetActorLocation();
	const FVector TargetDirection = (TargetLocation - StartLocation).GetSafeNormal2D();
	if (TargetDirection.IsZero())
	{
		return false;
	}

	FRotator LandingRotation = GetActorRotation();
	LandingRotation.Yaw = TargetDirection.Rotation().Yaw;
	FVector LandingLocation;
	if (!CalculateJumpLandingLocation(TargetLocation, LandingRotation, LandingLocation)
		|| FVector::DotProduct(LandingLocation - StartLocation, TargetDirection) < -UE_KINDA_SMALL_NUMBER)
	{
		return false;
	}

	FSwarmJumpAttackPose CurrentPose;
	CurrentPose.TorsoLeanDegrees = TorsoLeanDegrees;
	CurrentPose.LeftArmRotation = GetPartPose(ESwarmPartId::LeftArm).Rotator();
	CurrentPose.RightArmRotation = GetPartPose(ESwarmPartId::RightArm).Rotator();
	if (!AnimationComponent->StartJumpAttack(StartLocation, LandingLocation, CurrentPose))
	{
		return false;
	}

	if (!SetActorRotation(LandingRotation))
	{
		AnimationComponent->StopJumpAttack();
		return false;
	}

	JumpAttackViewer = ViewingPlayer;
	SetActorTickEnabled(true);
	return true;
}

// 몸통 숙임과 양팔의 몸통 로컬 목표 회전을 저장하고, 기존 파츠 배치 계산으로 이번 자세를 한 번 적용한다.
// 양다리는 배치 계산에서 역회전을 받아 숙임을 상쇄한다. 같은 자세를 유지하는 프레임에는 ISM을 다시 쓰지 않는다.
void ASwarmBossManager::ApplyJumpAttackPose(const FSwarmJumpAttackPose& Pose)
{
	FSwarmPart& LeftArm = Parts.FindChecked(ESwarmPartId::LeftArm);
	FSwarmPart& RightArm = Parts.FindChecked(ESwarmPartId::RightArm);
	const float LeanDegrees = FRotator::NormalizeAxis(Pose.TorsoLeanDegrees);
	const FQuat LeftRotation = Pose.LeftArmRotation.Quaternion();
	const FQuat RightRotation = Pose.RightArmRotation.Quaternion();
	if (LeanDegrees == TorsoLeanDegrees && LeftRotation.Equals(LeftArm.Pose, UE_SMALL_NUMBER)
		&& RightRotation.Equals(RightArm.Pose, UE_SMALL_NUMBER))
	{
		return;
	}

	TorsoLeanDegrees = LeanDegrees;
	LeftArm.Pose = LeftRotation;
	RightArm.Pose = RightRotation;
	ApplyPartPlacement(/*bPreserveParticleWorldPositions=*/false);
}

// 점프 공격 프레임의 보스 월드 위치와 부위 자세를 적용한다. 착지한 프레임에만 시작을 요청한 플레이어의 카메라를 흔든다.
void ASwarmBossManager::ApplyAnimationFrame(const FSwarmJumpAttackFrame& Frame)
{
	if (!GetActorLocation().Equals(Frame.ActorLocation, UE_SMALL_NUMBER))
	{
		SetActorLocation(Frame.ActorLocation);
	}

	ApplyJumpAttackPose(Frame.Pose);
	if (Frame.bJustLanded)
	{
		if (APlayerController* Viewer = JumpAttackViewer.Get())
		{
			if (ASwarmBossCameraManager* Camera = Cast<ASwarmBossCameraManager>(Viewer->PlayerCameraManager))
			{
				Camera->PlayJumpLandingShake();
			}
		}

		JumpAttackViewer.Reset();
	}
}

// FormDefinition의 부위 목록에 따라 InitialParticleCount를 가중치 비율로 나누고, 부위마다 도형 중심 기준의 구체 좌표를 계산한다.
// 정수 배분의 나머지는 RemainderPartId 부위가 받는다. 초기 설정값은 생존 수와 별도로 유지한다.
// 모든 부위의 계산이 성공하면 부위 ISM을 데이터 목록·부모 관계에 맞춰 만들거나 제거하고 다시 붙인 뒤 구체를 생성한다.
// 마지막으로 생성된 도형 크기와 데이터의 연결점·Gap·회전으로 각 부위 ISM을 부모 ISM 기준 위치에 놓는다.
// 성공한 설정은 부위별로 보관한다. 데이터 누락·잘못된 설정·생성 실패는 기존 상태를 유지하고 false를 반환한다.
bool ASwarmBossManager::GenerateInitialParts()
{
	if (InitialParticleCount < 0 || InitialParticleCount > 10000)
	{
		UE_LOG(LogSwarmBossManager, Warning, TEXT("InitialParticleCount must be between 0 and 10000."));
		return false;
	}

	if (!FormDefinition)
	{
		UE_LOG(LogSwarmBossManager, Warning, TEXT("FormDefinition is not assigned on %s."), *GetName());
		return false;
	}

	if (!ValidateFormDefinition(*FormDefinition))
	{
		return false;
	}

	const TMap<ESwarmPartId, int32> PartCounts = AllocatePartCounts(*FormDefinition, InitialParticleCount);

	// 모든 부위의 샘플링이 성공할 때까지 저장소와 ISM을 건드리지 않도록 결과를 먼저 모은다.
	TMap<ESwarmPartId, FSwarmSamplingSettings> PartSettings;
	TMap<ESwarmPartId, FSwarmSamplingResult> PartResults;

	for (const FSwarmPartDefinition& PartDefinition : FormDefinition->Parts)
	{
		FSwarmSamplingSettings Settings;
		Settings.Shape = PartDefinition.Shape;
		Settings.BoxHalfExtents = PartDefinition.BoxHalfExtentsRatio;
		Settings.ParticleCount = PartCounts.FindChecked(PartDefinition.PartId);
		Settings.PackingCoefficient = PackingCoefficient;
		Settings.Seed = GetPartSamplingSeed(PartDefinition.PartId);

		FSwarmSamplingResult Result = FSwarmShapeSampler::GenerateTargets(Settings, /*bKeepUnusedPoints=*/true);

		if (!Result.bSuccess)
		{
			UE_LOG(LogSwarmBossManager, Warning, TEXT("Initial sampling failed for %s part %s: %s"),
				*GetName(), *UEnum::GetValueAsString(PartDefinition.PartId), *Result.Message);
			return false;
		}

		PartSettings.Add(PartDefinition.PartId, Settings);
		PartResults.Add(PartDefinition.PartId, MoveTemp(Result));
	}

	TArray<FSwarmPartPlacement> Placements;
	Placements.Reserve(PartResults.Num());

	for (const FSwarmPartDefinition& PartDefinition : FormDefinition->Parts)
	{
		Placements.Add(FSwarmPartPlacement{PartDefinition.PartId, PartResults.FindChecked(PartDefinition.PartId).Points});
	}

	const FSwarmSamplingSettings& TorsoSettings = PartSettings.FindChecked(ESwarmPartId::Torso);

	// 샘플링이 모두 성공한 뒤에 ISM 구성을 데이터에 맞춘다. 이후 InitializeParticles()가 모든 부위를 다시 채운다.
	SyncPartInstances(*FormDefinition);

	// 전체를 다시 만들 때는 자세도 초기화한다. SyncPartInstances()는 같은 부위의 FSwarmPart를 재사용하므로 이전 자세가 남는다.
	AnimationComponent->StopJumpAttack();
	JumpAttackViewer.Reset();
	TorsoLeanDegrees = 0.0f;
	for (TPair<ESwarmPartId, FSwarmPart>& Pair : Parts)
	{
		Pair.Value.Pose = FQuat::Identity;
	}

	if (!InitializeParticles(Placements, TorsoSettings.ParticleRadius))
	{
		return false;
	}

	for (const TPair<ESwarmPartId, FSwarmSamplingSettings>& Pair : PartSettings)
	{
		FSwarmPart& Part = Parts.FindChecked(Pair.Key);
		Part.SamplingSettings = Pair.Value;
		Part.InitialTargets = MoveTemp(PartResults.FindChecked(Pair.Key));
		Part.HalfExtents = Part.InitialTargets.HalfExtents;
	}

	// 새로 만든 구체 좌표는 이미 각 부위 ISM 기준이므로 월드 위치 보존 없이 부위 위치만 정한다.
	ApplyPartPlacement(/*bPreserveParticleWorldPositions=*/false);

	return true;
}

// 초기 생성에 사용할 형태 데이터를 교체한다. 유효성은 다음 GenerateInitialParts() 호출 때 검사한다.
void ASwarmBossManager::SetFormDefinition(USwarmFormDefinition* NewFormDefinition)
{
	FormDefinition = NewFormDefinition;
}

// Definition을 이 Manager가 생성할 수 있는지 검사한다. 문제가 있으면 첫 번째 원인을 경고 로그로 남기고 false를 반환한다.
// 검사 항목: 부위 ID 유일성과 None/Preview 금지, 가중치가 0 이상이고 합이 0보다 큰지, 종횡비 유효성, 연결점이 -1~1인지, Gap이 0 이상인지, 회전 유효성, 부모가 같은 목록 안에 있는지,
// 부모 없는 최상위 부위가 몸통 하나뿐인지, 순환 연결이 없는지, 잔여 수신 부위가 목록 안에 있는지.
// 에디터의 Clamp 메타데이터는 코드·잘못된 에셋으로 들어온 값을 막지 못하므로 여기서 다시 검사한다.
bool ASwarmBossManager::ValidateFormDefinition(const USwarmFormDefinition& Definition) const
{
	auto Fail = [this, &Definition](const FString& Reason)
	{
		UE_LOG(LogSwarmBossManager, Warning, TEXT("Invalid FormDefinition %s for %s: %s"),
			*Definition.GetName(), *GetName(), *Reason);
		return false;
	};

	TMap<ESwarmPartId, ESwarmPartId> ParentOf;
	int64 WeightSum = 0;

	for (const FSwarmPartDefinition& Part : Definition.Parts)
	{
		const FString PartName = UEnum::GetValueAsString(Part.PartId);

		if (Part.PartId == ESwarmPartId::None || Part.PartId == ESwarmPartId::Preview)
		{
			return Fail(FString::Printf(TEXT("%s cannot be used as a part."), *PartName));
		}

		if (ParentOf.Contains(Part.PartId))
		{
			return Fail(FString::Printf(TEXT("%s is defined more than once."), *PartName));
		}

		if (Part.AllocationWeight < 0)
		{
			return Fail(FString::Printf(TEXT("%s has a negative allocation weight."), *PartName));
		}

		if (Part.BoxHalfExtentsRatio.ContainsNaN() || Part.BoxHalfExtentsRatio.GetMin() <= 0.0)
		{
			return Fail(FString::Printf(TEXT("%s box ratio must be finite and positive."), *PartName));
		}

		if (Part.ParentAnchor.ContainsNaN() || Part.ChildAnchor.ContainsNaN()
			|| Part.ParentAnchor.GetAbsMax() > 1.0 || Part.ChildAnchor.GetAbsMax() > 1.0)
		{
			return Fail(FString::Printf(TEXT("%s anchors must be finite and within -1 to 1."), *PartName));
		}

		if (!FMath::IsFinite(Part.Gap) || Part.Gap < 0.0f)
		{
			return Fail(FString::Printf(TEXT("%s gap must be finite and non-negative."), *PartName));
		}

		if (Part.RelativeRotation.ContainsNaN())
		{
			return Fail(FString::Printf(TEXT("%s relative rotation must be finite."), *PartName));
		}

		if (Part.ParentPartId == Part.PartId)
		{
			return Fail(FString::Printf(TEXT("%s cannot be its own parent."), *PartName));
		}

		ParentOf.Add(Part.PartId, Part.ParentPartId);
		WeightSum += Part.AllocationWeight;
	}

	if (WeightSum <= 0)
	{
		return Fail(TEXT("Allocation weights must sum to a positive value."));
	}

	if (!ParentOf.Contains(Definition.RemainderPartId))
	{
		return Fail(TEXT("RemainderPartId must be one of the defined parts."));
	}

	int32 RootCount = 0;

	for (const TPair<ESwarmPartId, ESwarmPartId>& Pair : ParentOf)
	{
		if (Pair.Value == ESwarmPartId::None)
		{
			++RootCount;

			if (Pair.Key != ESwarmPartId::Torso)
			{
				return Fail(TEXT("Only the torso can have no parent."));
			}
		}
		else if (!ParentOf.Contains(Pair.Value))
		{
			return Fail(FString::Printf(TEXT("%s refers to an undefined parent."), *UEnum::GetValueAsString(Pair.Key)));
		}
	}

	if (RootCount != 1)
	{
		return Fail(TEXT("Exactly one root part (the torso) is required."));
	}

	// 각 부위에서 부모를 따라 올라가 부위 수 이내에 최상위에 도달하지 못하면 순환 연결로 판단한다.
	for (const TPair<ESwarmPartId, ESwarmPartId>& Pair : ParentOf)
	{
		ESwarmPartId Current = Pair.Key;
		int32 Steps = 0;

		while (Current != ESwarmPartId::None && Steps <= ParentOf.Num())
		{
			Current = ParentOf.FindChecked(Current);
			++Steps;
		}

		if (Current != ESwarmPartId::None)
		{
			return Fail(FString::Printf(TEXT("%s is part of a parent cycle."), *UEnum::GetValueAsString(Pair.Key)));
		}
	}

	return true;
}

// 중앙 Particles 배열을 앞에서부터 읽어, 활성 상태이며 소속이 PartId인 구체를 최대 MaxCount개 선택한다.
// 반환값은 중앙 배열의 인덱스(ParticleId) 목록이다. 부족하면 있는 만큼, MaxCount가 0 이하이면 빈 배열을 반환한다.
// 구체의 소속이나 위치는 바꾸지 않으며, 가까운 순서가 아닌 중앙 배열 순서로 선택한다.
// 재분배의 부위 간 전달은 관절에 가까운 구체를 고르는 SelectParticlesNearest()를 사용한다.
TArray<int32> ASwarmBossManager::SelectPartParticleIds(ESwarmPartId PartId, int32 MaxCount) const
{
	TArray<int32> SelectedParticleIds;

	if (MaxCount <= 0)
	{
		return SelectedParticleIds;
	}

	const TArray<FSwarmParticle>& Particles = ParticleStore.GetParticles();
	SelectedParticleIds.Reserve(FMath::Min(MaxCount, ParticleStore.GetActiveParticleCount()));

	for (int32 ParticleId = 0; ParticleId < Particles.Num(); ++ParticleId)
	{
		const FSwarmParticle& Particle = Particles[ParticleId];

		if (!Particle.bActive || Particle.PartId != PartId)
		{
			continue;
		}

		SelectedParticleIds.Add(ParticleId);

		if (SelectedParticleIds.Num() == MaxCount)
		{
			break;
		}
	}

	return SelectedParticleIds;
}

// 이웃한 두 부위 사이 관절의 월드 위치를 반환한다. 순서는 상관없으며, 둘 중 한쪽이 다른 쪽의 부모여야 한다.
// 관절 위치는 부모 연결점과 자식 연결점의 가운데다. Placement가 있으면 계획된 도형 크기와 월드 Transform을 읽는다.
// 이웃이 아니거나 부위가 없으면 첫 번째 부위의 ISM 위치를 반환한다.
FVector ASwarmBossManager::GetJointWorldLocation(ESwarmPartId FirstPartId, ESwarmPartId SecondPartId,
	const FRebalancePlacement* Placement) const
{
	const FSwarmPart* First = Parts.Find(FirstPartId);
	const FSwarmPart* Second = Parts.Find(SecondPartId);

	if (!First || !Second || !IsValid(First->Instances) || !IsValid(Second->Instances))
	{
		return First && IsValid(First->Instances) ? First->Instances->GetComponentLocation() : GetActorLocation();
	}

	const FSwarmPart* Child = First->Definition.ParentPartId == SecondPartId ? First
		: Second->Definition.ParentPartId == FirstPartId ? Second : nullptr;

	if (!Child)
	{
		return First->Instances->GetComponentLocation();
	}

	const FSwarmPart* Parent = Child == First ? Second : First;
	const FSwarmPartDefinition& Definition = Child->Definition;
	const auto GetWorldAnchor = [Placement](const FSwarmPart& Part, const FVector& Anchor)
	{
		const ESwarmPartId PartId = Part.Definition.PartId;
		const FVector* HalfExtents = Placement ? Placement->HalfExtents.Find(PartId) : nullptr;
		const FTransform& WorldTransform = Placement
			? Placement->WorldTransforms.FindChecked(PartId) : Part.Instances->GetComponentTransform();
		return WorldTransform.TransformPosition(GetAnchorPoint(Part.Definition.Shape, Anchor,
			HalfExtents ? *HalfExtents : Part.HalfExtents));
	};
	const FVector ParentPoint = GetWorldAnchor(*Parent, Definition.ParentAnchor);
	const FVector ChildPoint = GetWorldAnchor(*Child, Definition.ChildAnchor);

	return 0.5 * (ParentPoint + ChildPoint);
}

// PartId 부위의 활성 구체 중 현재 월드 위치가 WorldPoint에 가까운 순서로 최대 MaxCount개를 골라 ParticleId 목록을 반환한다.
// ExcludedParticleIds에 있는 구체는 고르지 않는다. 거리가 같으면 ParticleId가 작은 쪽을 먼저 고른다.
// 공간 자료구조 없이 부위 구체 전체를 정렬한다. 재분배처럼 가끔 호출하는 용도이며, 매 프레임 호출하지 않는다.
TArray<int32> ASwarmBossManager::SelectParticlesNearest(ESwarmPartId PartId, const FVector& WorldPoint, int32 MaxCount,
	const TSet<int32>& ExcludedParticleIds) const
{
	TArray<int32> SelectedParticleIds;
	const FSwarmPart* Part = Parts.Find(PartId);

	if (MaxCount <= 0 || !Part || !IsValid(Part->Instances))
	{
		return SelectedParticleIds;
	}

	const FTransform PartTransform = Part->Instances->GetComponentTransform();
	const TArray<FSwarmParticle>& Particles = ParticleStore.GetParticles();
	TArray<TPair<double, int32>> Candidates;
	Candidates.Reserve(Part->InstanceToParticle.Num());

	for (int32 ParticleId : Part->InstanceToParticle)
	{
		if (Particles.IsValidIndex(ParticleId) && Particles[ParticleId].bActive && !ExcludedParticleIds.Contains(ParticleId))
		{
			const FVector WorldPosition = PartTransform.TransformPosition(Particles[ParticleId].LocalPosition);
			Candidates.Emplace(FVector::DistSquared(WorldPosition, WorldPoint), ParticleId);
		}
	}

	Candidates.Sort([](const TPair<double, int32>& A, const TPair<double, int32>& B)
	{
		return A.Key != B.Key ? A.Key < B.Key : A.Value < B.Value;
	});

	const int32 SelectedCount = FMath::Min(MaxCount, Candidates.Num());
	SelectedParticleIds.Reserve(SelectedCount);

	for (int32 Index = 0; Index < SelectedCount; ++Index)
	{
		SelectedParticleIds.Add(Candidates[Index].Value);
	}

	return SelectedParticleIds;
}

// Manager가 소유한 중앙 저장소에서 모든 부위의 생존 구체 수를 합친 값을 반환한다.
int32 ASwarmBossManager::GetActiveParticleCount() const
{
	return ParticleStore.GetActiveParticleCount();
}

// Manager가 소유한 중앙 저장소의 Particles 배열을 읽기 전용 참조로 반환한다.
// 배열에는 제거되어 bActive가 false인 구체도 남아 있다.
const TArray<FSwarmParticle>& ASwarmBossManager::GetParticles() const
{
	return ParticleStore.GetParticles();
}

// 군체 시작 시 도형별 초기 좌표로 구체 데이터와 메시 인스턴스를 구성한다.
// Placements에는 각 도형의 ID와 해당 도형 중심 기준의 좌표 목록을 전달한다.
// 입력을 확인한 뒤 저장소와 인스턴스를 초기화하므로, 다시 호출하면 기존 구체도 새로 생성된다.
// 초기화에 성공하면 true, 도형별 입력이 누락·중복되거나 ISM이 유효하지 않으면 false를 반환한다.
bool ASwarmBossManager::InitializeParticles(TConstArrayView<FSwarmPartPlacement> Placements, double ParticleRadius)
{
	if (Placements.Num() != Parts.Num())
	{
		return false;
	}

	int32 TotalCount = 0;
	TSet<ESwarmPartId> PlacedParts;

	for (const FSwarmPartPlacement& Placement : Placements)
	{
		const FSwarmPart* Part = Parts.Find(Placement.PartId);

		if (!Part || !IsValid(Part->Instances) || PlacedParts.Contains(Placement.PartId))
		{
			return false;
		}

		PlacedParts.Add(Placement.PartId);
		TotalCount += Placement.LocalPositions.Num();
	}

	ResetParticles(TotalCount, ParticleRadius);

	for (const FSwarmPartPlacement& Placement : Placements)
	{
		AddPartParticles(Placement, ParticleRadius);
	}

	return true;
}

// Placement의 로컬 좌표마다 해당 도형의 메시 인스턴스와 Particles 배열 원소를 추가한다.
// 구체에는 InstanceIndex를, 도형의 InstanceToParticle 배열에는 ParticleId를 기록한다.
// 재사용한 ISM에도 충돌을 끈 상태를 적용한 뒤 인스턴스를 추가한다.
void ASwarmBossManager::AddPartParticles(const FSwarmPartPlacement& Placement, double ParticleRadius)
{
	FSwarmPart& Part = Parts.FindChecked(Placement.PartId);
	UInstancedStaticMeshComponent* Instances = Part.Instances.Get();

	TArray<FTransform> Transforms;
	Transforms.Reserve(Placement.LocalPositions.Num());

	// Engine BasicShapes/Sphere의 반지름은 50cm이다.
	const FVector ParticleScale(ParticleRadius / 50.0);

	for (const FVector& Point : Placement.LocalPositions)
	{
		Transforms.Emplace(FQuat::Identity, Point, ParticleScale);
	}

	Instances->SetCollisionProfileName(TEXT("NoCollision"));
	Instances->SetRemoveSwap();

	const TArray<int32> NewInstanceIndices = Instances->AddInstances(
		Transforms,
		/*bShouldReturnIndices=*/true,
		/*bWorldSpace=*/false,
		/*bUpdateNavigation=*/false);

	check(NewInstanceIndices.Num() == Placement.LocalPositions.Num());
	const int32 FirstParticleId = ParticleStore.AddParticles(Placement.PartId, Placement.LocalPositions);

	Part.InstanceToParticle.Init(INDEX_NONE, Instances->GetInstanceCount());

	for (int32 PointIndex = 0; PointIndex < NewInstanceIndices.Num(); ++PointIndex)
	{
		const int32 ParticleId = FirstParticleId + PointIndex;
		const int32 InstanceIndex = NewInstanceIndices[PointIndex];

		ParticleStore.SetInstanceIndex(ParticleId, InstanceIndex);
		Part.InstanceToParticle[InstanceIndex] = ParticleId;
	}
}

// 구체 이동·재분배 대기를 지우고 각 ISM과 InstanceToParticle 배열을 비운다. Play 중인 보스의 방향 추적 Tick은 유지한다.
// 중앙 저장소와 피격 격자를 비우고 ExpectedParticleCount개를 위한 용량을 확보한다.
// 구체 ID가 다시 할당되므로 아직 비교 입력으로 저장되지 않은 피격 기록도 지운다.
// ParticleRadius는 초기 구체의 로컬 반지름(cm)이며, 기준 투사체 반지름과 합쳐 격자의 셀 크기를 정한다.
void ASwarmBossManager::ResetParticles(int32 ExpectedParticleCount, double ParticleRadius)
{
	SetActorTickEnabled(HasActorBegunPlay() && !Parts.IsEmpty());
	bRebalancePending = false;
	bHasPendingParticleMovement = false;
	ParticleMovementTiming = {};
#if WITH_DEV_AUTOMATION_TESTS
	PendingDominoHitParticles.Reset();
#endif

	for (TPair<ESwarmPartId, FSwarmPart>& Entry : Parts)
	{
		FSwarmPart& Part = Entry.Value;

		if (IsValid(Part.Instances))
		{
			Part.Instances->ClearInstances();
		}

		Part.InstanceToParticle.Reset();
	}

	const double HitGridCellSize = 2.0 * (ReferenceProjectileRadius + ParticleRadius);
	ParticleStore.Reset(ExpectedParticleCount, HitGridCellSize);
}

// HitComponent와 같은 메시 컴포넌트를 가진 Parts 항목을 찾아 반환한다.
// 반환된 항목에는 해당 도형의 ISM과 인스턴스 번호를 ParticleId로 바꾸는 배열이 있다. 없으면 nullptr를 반환한다.
FSwarmPart* ASwarmBossManager::FindPartByComponent(const UPrimitiveComponent* HitComponent)
{
	for (TPair<ESwarmPartId, FSwarmPart>& Entry : Parts)
	{
		if (Entry.Value.Instances.Get() == HitComponent)
		{
			return &Entry.Value;
		}
	}

	return nullptr;
}

// 조회가 끝난 뒤 Particles 배열의 인덱스인 ParticleIds로 활성 구체를 제거하고 실제 제거한 수를 반환한다.
// 교환 삭제로 인스턴스 번호가 바뀔 수 있으므로 매번 구체의 현재 소속과 InstanceIndex를 읽는다.
// 범위를 벗어나거나 이미 비활성인 ID는 건너뛴다. 피격 비교를 켠 월드에서는 제거한 구체의 ID와 당시 부위를 기록한다.
int32 ASwarmBossManager::RemoveHitParticles(TConstArrayView<int32> ParticleIds)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(Swarm_RemoveHits);
	const TArray<FSwarmParticle>& Particles = ParticleStore.GetParticles();
	int32 RemovedCount = 0;
#if WITH_DEV_AUTOMATION_TESTS
	const UWorld* World = GetWorld();
	const bool bCaptureHit = World && ArmedDominoHitWorld.Get() == World;
#endif

	for (int32 ParticleId : ParticleIds)
	{
		if (!Particles.IsValidIndex(ParticleId) || !Particles[ParticleId].bActive)
		{
			continue;
		}

		const FSwarmParticle& Particle = Particles[ParticleId];
		const ESwarmPartId HitPartId = Particle.PartId;
		const FSwarmPart* Part = Parts.Find(HitPartId);
		if (Part && RemoveInstance(Part->Instances, Particle.InstanceIndex))
		{
			++RemovedCount;
#if WITH_DEV_AUTOMATION_TESTS
			if (bCaptureHit)
			{
				PendingDominoHitParticles.Emplace(HitPartId, ParticleId);
			}
#endif
		}
	}

	return RemovedCount;
}

// HitComponent가 가리키는 도형에서 InstanceIndex번 구체를 제거한다.
// 마지막 메시 인스턴스가 삭제된 자리를 채우면, 그 구체의 InstanceIndex와 InstanceToParticle을 함께 갱신한다.
// 제거한 구체는 Particles 배열에 비활성 상태로 남기며, 실제 삭제가 성공했을 때 true를 반환한다.
bool ASwarmBossManager::RemoveInstance(const UPrimitiveComponent* HitComponent, int32 InstanceIndex)
{
	if (!IsValid(HitComponent))
	{
		return false;
	}

	FSwarmPart* Part = FindPartByComponent(HitComponent);

	if (!Part)
	{
		return false;
	}

	UInstancedStaticMeshComponent* Instances = Part->Instances.Get();
	TArray<int32>& InstanceToParticle = Part->InstanceToParticle;

	if (InstanceToParticle.Num() != Instances->GetInstanceCount()
		|| !InstanceToParticle.IsValidIndex(InstanceIndex))
	{
		return false;
	}

	const int32 RemovedParticleId = InstanceToParticle[InstanceIndex];
	const int32 LastInstanceIndex = InstanceToParticle.Num() - 1;
	const int32 LastParticleId = InstanceToParticle[LastInstanceIndex];

	if (!Instances->RemoveInstance(InstanceIndex))
	{
		return false;
	}

	ParticleStore.DeactivateParticle(RemovedParticleId);

	// ISM과 같은 방식으로 마지막 항목을 삭제한 자리에 옮긴다.
	InstanceToParticle.RemoveAtSwap(InstanceIndex, EAllowShrinking::No);

	if (InstanceIndex != LastInstanceIndex)
	{
		ParticleStore.SetInstanceIndex(LastParticleId, InstanceIndex);
	}

	// 손실 자동 재분배는 여기서 바로 하지 않고 Tick으로 미룬다. 같은 프레임의 여러 제거와
	// 피해 구간(관통 투사체 한 발 등)이 끝날 때까지의 제거를 한 번의 재분배로 묶기 위해서다.
	if (bAutoRebalanceOnLoss)
	{
		bRebalancePending = true;
		SetActorTickEnabled(true);
	}

	return true;
}

// 중앙 배열의 활성 ParticleId 하나를 DestinationPartId 부위로 옮기고, 양쪽 ISM과 연결 정보를 갱신한다.
// 현재 월드 Transform과 기존 목표의 월드 위치를 유지하도록 목적지 ISM 기준 좌표로 변환한다.
// 중앙 ParticleId와 전체 생존 수는 유지하며, 새 이동 목표를 배정하거나 Tick을 켜지 않는다.
// 잘못된 ID·부위, 비활성 구체, 동일 부위 요청은 false를 반환한다. 소속 변경이 완료되면 true를 반환한다.
bool ASwarmBossManager::TransferParticle(int32 ParticleId, ESwarmPartId DestinationPartId)
{
	return TransferParticleToPosition(ParticleId, DestinationPartId, nullptr, nullptr);
}

// 활성 ParticleId를 목적지 ISM으로 옮기고 두 부위의 인스턴스 대응표를 갱신한다.
// 최종 로컬 좌표와 목표를 넘기면 그 값으로 인스턴스를 바로 추가한다. 생략하면 현재 월드 위치와 목표를 유지한다.
// 목적지 추가나 출발지 제거에 실패하면 false를 반환하고 이전 소속을 유지한다.
bool ASwarmBossManager::TransferParticleToPosition(int32 ParticleId, ESwarmPartId DestinationPartId,
	const FVector* FinalLocalPosition, const FVector* FinalLocalTarget)
{
	const TArray<FSwarmParticle>& Particles = ParticleStore.GetParticles();

	if (!Particles.IsValidIndex(ParticleId))
	{
		return false;
	}

	const FSwarmParticle& Particle = Particles[ParticleId];

	if (!Particle.bActive || Particle.PartId == DestinationPartId)
	{
		return false;
	}

	FSwarmPart* SourcePart = Parts.Find(Particle.PartId);
	FSwarmPart* DestinationPart = Parts.Find(DestinationPartId);

	if (!SourcePart || !DestinationPart
		|| !IsValid(SourcePart->Instances) || !IsValid(DestinationPart->Instances)
		|| SourcePart->Instances == DestinationPart->Instances)
	{
		return false;
	}

	UInstancedStaticMeshComponent* SourceInstances = SourcePart->Instances.Get();
	UInstancedStaticMeshComponent* DestinationInstances = DestinationPart->Instances.Get();
	const int32 SourceInstanceIndex = Particle.InstanceIndex;

	if (SourcePart->InstanceToParticle.Num() != SourceInstances->GetInstanceCount()
		|| DestinationPart->InstanceToParticle.Num() != DestinationInstances->GetInstanceCount()
		|| !SourcePart->InstanceToParticle.IsValidIndex(SourceInstanceIndex)
		|| SourcePart->InstanceToParticle[SourceInstanceIndex] != ParticleId)
	{
		return false;
	}

	FTransform WorldTransform;
	const FTransform DestinationTransform = DestinationInstances->GetComponentTransform();

	if (!SourceInstances->GetInstanceTransform(SourceInstanceIndex, WorldTransform, /*bWorldSpace=*/true)
		|| DestinationTransform.GetScale3D().GetAbsMin() <= UE_SMALL_NUMBER)
	{
		return false;
	}

	// 위치는 인스턴스가 아니라 중앙 데이터에서 읽는다. 재분배의 관절 재배치는 중앙 좌표만 고치고 인스턴스는 다음 이동 갱신에서
	// 쓰므로, 같은 재분배 안에서 이어지는 전달 시점에는 인스턴스 위치가 아직 이전 값일 수 있다(회전·크기는 인스턴스 값을 쓴다).
	WorldTransform.SetLocation(SourceInstances->GetComponentTransform().TransformPosition(Particle.LocalPosition));

	FTransform DestinationLocalTransform = WorldTransform.GetRelativeTransform(DestinationTransform);
	if (FinalLocalPosition)
	{
		DestinationLocalTransform.SetLocation(*FinalLocalPosition);
	}
	const FVector DestinationLocalPosition = DestinationLocalTransform.GetLocation();
	const FVector WorldTarget = SourceInstances->GetComponentTransform().TransformPosition(Particle.TargetLocalPosition);
	const FVector DestinationLocalTarget = FinalLocalTarget ? *FinalLocalTarget
		: Particle.LocalPosition == Particle.TargetLocalPosition
			? DestinationLocalPosition : DestinationTransform.InverseTransformPosition(WorldTarget);

	if (DestinationLocalTransform.ContainsNaN() || DestinationLocalTarget.ContainsNaN())
	{
		return false;
	}

	const int32 LastSourceIndex = SourcePart->InstanceToParticle.Num() - 1;
	const int32 LastSourceParticleId = SourcePart->InstanceToParticle.Last();

	// 목적지에 먼저 추가하고, 출발지에서 제거하지 못하면 새로 추가한 인스턴스만 되돌린다.
	const int32 DestinationInstanceIndex = DestinationInstances->AddInstance(DestinationLocalTransform);

	if (DestinationInstanceIndex == INDEX_NONE)
	{
		return false;
	}

	if (!SourceInstances->RemoveInstance(SourceInstanceIndex))
	{
		const bool bRolledBack = DestinationInstances->RemoveInstance(DestinationInstanceIndex);
		ensureMsgf(bRolledBack, TEXT("Failed to roll back particle transfer."));
		return false;
	}

	SourcePart->InstanceToParticle.RemoveAtSwap(SourceInstanceIndex, EAllowShrinking::No);

	if (SourceInstanceIndex != LastSourceIndex)
	{
		ParticleStore.SetInstanceIndex(LastSourceParticleId, SourceInstanceIndex);
	}

	// AddInstance는 끝에 추가하므로 목적지 연결 배열도 같은 번호에 ParticleId를 추가한다.
	check(DestinationInstanceIndex == DestinationPart->InstanceToParticle.Num());
	DestinationPart->InstanceToParticle.Add(ParticleId);
	ParticleStore.UpdateParticlePart(ParticleId, DestinationPartId, DestinationInstanceIndex,
		DestinationLocalPosition, DestinationLocalTarget);

	return true;
}

// SourcePartId 부위에서 목표 좌표 수만큼 활성 구체를 배열 순서로 선택해 DestinationPartId 부위로 보낸다.
// TargetLocalPositions는 목적지 ISM 기준이며, 전달에 성공한 구체에 앞에서부터 하나씩 배정한다.
// 목표가 비어 있거나 유효하지 않은 좌표가 포함되면 아무것도 변경하지 않고 0을 반환한다.
// 부위가 잘못됐거나 같아도 0을 반환한다. 개별 전달 실패는 건너뛰고 실제 소속 변경 성공 수를 반환한다.
// 목표 생성·공간 검색·겹침 검사는 수행하지 않으며, 전체 생존 수는 유지한다.
int32 ASwarmBossManager::TransferParticlesToTargets(ESwarmPartId SourcePartId, ESwarmPartId DestinationPartId,
	TConstArrayView<FVector> TargetLocalPositions)
{
	if (TargetLocalPositions.IsEmpty() || SourcePartId == DestinationPartId
		|| !Parts.Contains(SourcePartId) || !Parts.Contains(DestinationPartId))
	{
		return 0;
	}

	for (const FVector& Target : TargetLocalPositions)
	{
		if (Target.ContainsNaN())
		{
			return 0;
		}
	}

	const TArray<int32> ParticleIds = SelectPartParticleIds(SourcePartId, TargetLocalPositions.Num());
	int32 TransferredCount = 0;

	for (int32 ParticleId : ParticleIds)
	{
		if (!TransferParticle(ParticleId, DestinationPartId))
		{
			continue;
		}

		const FVector TargetLocalPosition = TargetLocalPositions[TransferredCount];
		++TransferredCount;

		if (!AssignParticleTarget(ParticleId, TargetLocalPosition))
		{
			UE_LOG(LogSwarmBossManager, Warning,
				TEXT("Transfer: target assignment failed for ParticleId=%d."), ParticleId);
		}
	}

	return TransferredCount;
}

// 두 부위의 현재 생존 수 합계를 FirstWeight:SecondWeight로 나눠 RebalanceToCounts()로 맞춘다.
// 두 번째 부위의 목표 개수는 정수로 버림하고 나머지는 첫 번째 부위에 배정한다.
// 가중치는 0 이상이고 합이 양수여야 한다. 가중치 0인 부위는 구체를 모두 다른 부위로 보낸다.
// 부위가 같거나 없거나 가중치가 잘못되면 상태를 바꾸지 않고 false를 반환한다. 그 밖의 동작과 반환값은 RebalanceToCounts()와 같다.
bool ASwarmBossManager::RebalanceParts(ESwarmPartId FirstPartId, ESwarmPartId SecondPartId,
	int32 FirstWeight, int32 SecondWeight)
{
	const FSwarmPart* FirstPart = Parts.Find(FirstPartId);
	const FSwarmPart* SecondPart = Parts.Find(SecondPartId);

	if (FirstPartId == SecondPartId || FirstWeight < 0 || SecondWeight < 0 || int64(FirstWeight) + SecondWeight <= 0
		|| !FirstPart || !SecondPart)
	{
		return false;
	}

	const int32 TotalCount = FirstPart->InstanceToParticle.Num() + SecondPart->InstanceToParticle.Num();
	const int32 SecondTargetCount = int32(int64(TotalCount) * SecondWeight / (int64(FirstWeight) + SecondWeight));
	const TPair<ESwarmPartId, int32> TargetCounts[] =
	{
		{FirstPartId, TotalCount - SecondTargetCount},
		{SecondPartId, SecondTargetCount}
	};

	return RebalanceToCounts(TargetCounts);
}

// PartTargetCounts에 적힌 각 부위의 생존 구체 수를 목표 개수로 맞춘다. 목록에 없는 부위는 구체 수를 바꾸지 않는다.
// 목표 개수 합은 목록 부위의 현재 개수 합과 같아야 하며, 부위가 중복되거나 없거나 둘 미만이면 상태를 바꾸지 않고 false를 반환한다.
// 전달 계획을 먼저 만든 뒤 개수가 바뀌거나 구체를 보내고 받을 부위의 최초 목표점을 재사용하거나 재샘플링한다.
// 새 배치의 관절과 부위에 대한 전달·배정을 먼저 계산한다. 구체는 재배치 전 월드 위치를 출발점으로 사용한다.
// 준비가 성공하면 DeltaTime만큼 이동한 위치로 적용한다. 직접 호출은 DeltaTime이 0이라 현재 월드 위치를 유지한다.
// OutMovement가 있으면 실제 적용한 경우에만 이후 이동이 남았는지 기록한다.
// 재분배를 계획하고 적용하기까지 걸린 전체 시간을 한 줄로 기록한다.
// 재구성 시간이 유효한 양수가 아니면 거부한다. 모든 부위가 이미 목표 개수이면 아무것도 바꾸지 않고 true를 반환한다.
// 게임 스레드에서 부위별 입력을 준비하고 Assign()을 병렬로 실행한다. 모든 부위의 배정이 성공해야 실제 구체에 적용한다.
// 비교할 피격이 기록된 경우 실제 적용에 성공한 부위의 배정 입력과 BFS 목표 인덱스로 최근 피격 기록을 갱신한다.
// PIE 조회 계측이 켜져 있으면 각 워커의 통계를 재분배가 끝난 뒤 한 번 출력한다.
// 적용 중 전달이 일부만 성공하면 성공한 변경은 유지하고 false를 반환한다.
bool ASwarmBossManager::RebalanceToCounts(TConstArrayView<TPair<ESwarmPartId, int32>> PartTargetCounts,
	float DeltaTime, TOptional<bool>* OutMovement)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(Swarm_Rebalance);

	const double RebalanceStart = FPlatformTime::Seconds();

	if (!FMath::IsFinite(ReconstructionDuration) || ReconstructionDuration <= 0.0f || PartTargetCounts.Num() < 2)
	{
		return false;
	}

	const int32 PartCount = PartTargetCounts.Num();
	TArray<FSwarmPart*> TargetParts;
	TSet<ESwarmPartId> SeenPartIds;
	int64 CountDifference = 0;
	bool bAlreadyBalanced = true;

	for (const TPair<ESwarmPartId, int32>& Pair : PartTargetCounts)
	{
		FSwarmPart* Part = Parts.Find(Pair.Key);

		if (!Part || !IsValid(Part->Instances) || Pair.Value < 0 || SeenPartIds.Contains(Pair.Key))
		{
			return false;
		}

		// Surplus는 (현재 개수 - 목표 개수)다. 양수는 보내야 할 수, 음수는 받아야 할 수다.
		const int32 Surplus = Part->InstanceToParticle.Num() - Pair.Value;
		SeenPartIds.Add(Pair.Key);
		TargetParts.Add(Part);
		CountDifference += Surplus;
		bAlreadyBalanced &= Surplus == 0;
	}

	if (CountDifference != 0)
	{
		return false;
	}

	if (bAlreadyBalanced)
	{
#if WITH_DEV_AUTOMATION_TESTS
		if (!PendingDominoHitParticles.IsEmpty())
		{
			PendingDominoHitParticles.Reset();
			if (DominoHitCapture.World.Get() == GetWorld())
			{
				DominoHitCapture = {};
			}
		}
#endif
		return true;
	}

	// 부위 트리 위에서 이웃 부위끼리만 넘기는 전달 계획을 만든다. 목록에 없는 부위는 개수를 바꾸지 않고 길목 역할만 한다.
	TMap<ESwarmPartId, ESwarmPartId> Parents;
	TMap<ESwarmPartId, int32> CurrentCounts;
	TMap<ESwarmPartId, int32> TargetCounts;

	for (const TPair<ESwarmPartId, FSwarmPart>& Pair : Parts)
	{
		Parents.Add(Pair.Key, Pair.Value.Definition.ParentPartId);
		CurrentCounts.Add(Pair.Key, Pair.Value.InstanceToParticle.Num());
		TargetCounts.Add(Pair.Key, Pair.Value.InstanceToParticle.Num());
	}

	for (int32 Index = 0; Index < PartCount; ++Index)
	{
		TargetCounts[PartTargetCounts[Index].Key] = PartTargetCounts[Index].Value;
	}

	TArray<FSwarmTransferShipment> Shipments;

	if (!FSwarmTransferPlanner::Plan(Parents, CurrentCounts, TargetCounts, Shipments))
	{
		UE_LOG(LogSwarmBossManager, Warning, TEXT("Rebalance %s: transfer planning failed."), *GetName());
		return false;
	}

	TSet<ESwarmPartId> TouchedPartIds;
	for (const FSwarmTransferShipment& Shipment : Shipments)
	{
		TouchedPartIds.Add(Shipment.Path[0]);
		TouchedPartIds.Add(Shipment.Path.Last());
	}
	TArray<FSwarmSamplingResult> Results;
	Results.SetNum(PartCount);
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(Swarm_PrepareRebalanceTargets);
		for (int32 Index = 0; Index < PartCount; ++Index)
		{
			const ESwarmPartId PartId = PartTargetCounts[Index].Key;
			const int32 TargetCount = PartTargetCounts[Index].Value;
			if (CurrentCounts.FindChecked(PartId) == TargetCount && !TouchedPartIds.Contains(PartId))
			{
				continue;
			}

			const FSwarmPart& Part = *TargetParts[Index];
			if (TryReuseInitialTargets(Part, TargetCount, Results[Index]))
			{
				continue;
			}

			FSwarmSamplingSettings Settings = Part.SamplingSettings;
			Settings.ParticleCount = TargetCount;
			Settings.CandidatesPerPoint = RebalanceCandidatesPerPoint;
			Results[Index] = FSwarmShapeSampler::GenerateTargets(Settings);

			if (!Results[Index].bSuccess)
			{
				UE_LOG(LogSwarmBossManager, Warning, TEXT("Rebalance sampling failed for %s: %s"),
					*UEnum::GetValueAsString(PartId), *Results[Index].Message);
				return false;
			}
		}
	}
	FRebalancePlacement Placement;
	for (int32 Index = 0; Index < PartCount; ++Index)
	{
		if (Results[Index].bSuccess)
		{
			Placement.HalfExtents.Add(PartTargetCounts[Index].Key, Results[Index].HalfExtents);
		}
	}

	CalculatePartPlacement(Placement);

	TSet<int32> MovedParticleIds;
	TMap<int32, ESwarmPartId> Destinations;

	for (const FSwarmTransferShipment& Shipment : Shipments)
	{
		const ESwarmPartId SourcePartId = Shipment.Path[0];
		const ESwarmPartId DestinationPartId = Shipment.Path.Last();
		const FVector JointLocation = GetJointWorldLocation(SourcePartId, Shipment.Path[1], &Placement);
		const TArray<int32> ParticleIds =
			SelectParticlesNearest(SourcePartId, JointLocation, Shipment.Count, MovedParticleIds);
		if (ParticleIds.Num() != Shipment.Count)
		{
			return false;
		}

		for (int32 ParticleId : ParticleIds)
		{
			MovedParticleIds.Add(ParticleId);
			Destinations.Add(ParticleId, DestinationPartId);
		}
	}

	if (!PrepareRebalanceParticles(Placement, Destinations))
	{
		return false;
	}

	TMap<ESwarmPartId, TArray<int32>> PlannedMembers;
	for (int32 ParticleId = 0; ParticleId < Placement.Particles.Num(); ++ParticleId)
	{
		const FSwarmParticle& Particle = Placement.Particles[ParticleId];
		if (Particle.bActive)
		{
			PlannedMembers.FindOrAdd(Particle.PartId).Add(ParticleId);
		}
	}

	struct FPartAssignment
	{
		ESwarmPartId PartId;
		TArray<FVector> Starts;
		TConstArrayView<FVector> Targets;
		FSwarmAssignSettings Settings;
		TArray<int32> TargetIndices;
		bool bSuccess = false;
#if WITH_DEV_AUTOMATION_TESTS
		FSwarmAssignStats Stats;
#endif
	};

	TArray<FPartAssignment> Assignments;
#if WITH_DEV_AUTOMATION_TESTS
	const UWorld* World = GetWorld();
	const bool bLogLiveFindWithin = !RebalanceTestResult && World && World->WorldType == EWorldType::PIE
		&& CVarSwarmFindWithinStats.GetValueOnGameThread() != 0;
	const bool bProfileFindWithin = bLogLiveFindWithin || (RebalanceTestResult && RebalanceTestResult->bProfileFindWithin);
	const bool bCollectAssignStats = bProfileFindWithin || (RebalanceTestResult && RebalanceTestResult->bProbeDomino);
	double AssignmentMs = 0.0;
#endif
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(Swarm_AssignRebalanceParts);
#if WITH_DEV_AUTOMATION_TESTS
		const double AssignmentStart = RebalanceTestResult || bLogLiveFindWithin ? FPlatformTime::Seconds() : 0.0;
#endif
		Assignments.Reserve(PartCount);

		// 생존 구체 전체를 새 목표와 1:1로 짝짓기 위해 ParticleId 순서의 시작점과 기존 순서의 목표점을 준비한다.
		for (int32 Index = 0; Index < PartCount; ++Index)
		{
			const FSwarmSamplingResult& Result = Results[Index];
			if (!Result.bSuccess)
			{
				continue;
			}

			const ESwarmPartId PartId = PartTargetCounts[Index].Key;
			const int32 TargetCount = PartTargetCounts[Index].Value;
			// 모든 구체를 내보낸 부위도 빈 시작점·목표점 배열로 배정한다.
			const TArray<int32>& ParticleIds = PlannedMembers.FindOrAdd(PartId);

			if (ParticleIds.Num() != TargetCount || Result.Points.Num() != TargetCount)
			{
				return false;
			}

			const FSwarmPart& Part = *TargetParts[Index];
			FPartAssignment& Assignment = Assignments.AddDefaulted_GetRef();
			Assignment.PartId = PartId;
			Assignment.Targets = Result.Points;
			Assignment.Starts.Reserve(TargetCount);

			// 기존 구체는 현재 부위 로컬 위치에서, 유입 구체는 현재 위치를 목적지 도형 내부로 붙인 점에서 배정한다.
			// 유입 시작점을 관절이나 연결점 하나로 모으면 가까운 목표가 부족해 도미노 사슬이 퍼지기 어렵다.
			for (int32 ParticleId : ParticleIds)
			{
				const FVector& Position = Placement.Particles[ParticleId].LocalPosition;
				Assignment.Starts.Add(MovedParticleIds.Contains(ParticleId)
					? FSwarmShapeSampler::ClampInside(Position, Part.Definition.Shape, Result.HalfExtents) : Position);
			}

			const FSwarmSamplingSettings& Sampling = Part.SamplingSettings;
			const double MinimumSpacing = 2.0 * Sampling.ParticleRadius + Sampling.SpacingMargin;
			// 격자 크기는 탐색 비용만 바꾸고, 도미노의 먼 이동 기준은 구체 중심 최소 간격을 기준으로 유지한다.
			Assignment.Settings.CellSize = MinimumSpacing * 2.0;
			Assignment.Settings.LongMoveThreshold = MinimumSpacing * LongMoveThresholdScale;
			Assignment.Settings.MaxLongMoveRepairs = MaxLongMoveRepairs;
#if WITH_DEV_AUTOMATION_TESTS
			Assignment.Settings.bProfileFindWithin = bProfileFindWithin;
			if (RebalanceTestResult)
			{
				Assignment.Settings.DominoSearch = RebalanceTestResult->DominoSearch;
				Assignment.Settings.bMeasureDominoHeap = RebalanceTestResult->bDetailedDominoProbe;
				Assignment.Settings.bCaptureGreedyAssignment = RebalanceTestResult->bDetailedDominoProbe;
			}
#endif
		}

		EParallelForFlags Flags = EParallelForFlags::Unbalanced;
#if WITH_DEV_AUTOMATION_TESTS
		if (RebalanceTestResult && RebalanceTestResult->bForceSingleThread)
		{
			Flags |= EParallelForFlags::ForceSingleThread;
		}
#endif

		// 각 작업은 자기 부위만 계산한다. ParallelFor가 반환할 때까지 Assignments와 Results의 배열을 유지한다.
#if WITH_DEV_AUTOMATION_TESTS
		ParallelFor(Assignments.Num(), [PartAssignments = Assignments.GetData(), bCollectAssignStats](int32 Index)
#else
		ParallelFor(Assignments.Num(), [PartAssignments = Assignments.GetData()](int32 Index)
#endif
		{
			FPartAssignment& Assignment = PartAssignments[Index];
			Assignment.bSuccess = FSwarmTargetAssigner::Assign(Assignment.Starts, Assignment.Targets,
				Assignment.Settings, Assignment.TargetIndices
#if WITH_DEV_AUTOMATION_TESTS
				, bCollectAssignStats ? &Assignment.Stats : nullptr
#endif
			);
		}, Flags);

		for (const FPartAssignment& Assignment : Assignments)
		{
			if (!Assignment.bSuccess)
			{
				return false;
			}
		}
#if WITH_DEV_AUTOMATION_TESTS
		if (RebalanceTestResult || bLogLiveFindWithin)
		{
			AssignmentMs = (FPlatformTime::Seconds() - AssignmentStart) * 1000.0;
		}
#endif
	}

	for (const FPartAssignment& Assignment : Assignments)
	{
		const TArray<int32>& ParticleIds = PlannedMembers.FindChecked(Assignment.PartId);
		for (int32 ParticleIndex = 0; ParticleIndex < ParticleIds.Num(); ++ParticleIndex)
		{
			FSwarmParticle& Particle = Placement.Particles[ParticleIds[ParticleIndex]];
			Particle.TargetLocalPosition = Assignment.Targets[Assignment.TargetIndices[ParticleIndex]];
			Particle.RemainingMoveTime = Particle.LocalPosition == Particle.TargetLocalPosition ? 0.0f : ReconstructionDuration;
		}
	}

	bool bApplied = false;
	const bool bStillMoving = UpdateParticleMovement(DeltaTime, &Placement, &bApplied);
	const double RebalanceMs = (FPlatformTime::Seconds() - RebalanceStart) * 1000.0;
	if (OutMovement)
	{
		*OutMovement = bStillMoving;
	}

#if WITH_DEV_AUTOMATION_TESTS
	if (bApplied && bLogLiveFindWithin)
	{
		FFindWithinRebalanceProfile Profile;
		for (const FPartAssignment& Assignment : Assignments)
		{
			Profile.Add(Assignment.PartId, Assignment.Stats);
		}
		const FString Label = FString::Printf(TEXT("PIE Greedy (rebalance wall %.3f ms)"), RebalanceMs);
		LogFindWithinProfile(*Label, AssignmentMs, Profile);
	}

	if (bApplied && !RebalanceTestResult && !PendingDominoHitParticles.IsEmpty())
	{
		DominoHitCapture = {};
		DominoHitCapture.World = GetWorld();
		DominoHitCapture.RemovedParticles = MoveTemp(PendingDominoHitParticles);
		DominoHitCapture.Parts.Reserve(Assignments.Num());
		for (FPartAssignment& Assignment : Assignments)
		{
			FDominoHitPartInput& Part = DominoHitCapture.Parts.AddDefaulted_GetRef();
			Part.PartId = Assignment.PartId;
			Part.Starts = MoveTemp(Assignment.Starts);
			Part.Targets.Append(Assignment.Targets.GetData(), Assignment.Targets.Num());
			Part.Settings = Assignment.Settings;
			Part.LiveTargetIndices = MoveTemp(Assignment.TargetIndices);
		}
		DominoHitCapture.LiveRebalanceMs = RebalanceMs;
		if (ArmedDominoHitWorld.Get() == GetWorld())
		{
			ArmedDominoHitWorld.Reset();
		}
	}

	if (RebalanceTestResult && RebalanceTestResult->bRecordAssignment)
	{
		RebalanceTestResult->AssignmentMs = AssignmentMs;
		RebalanceTestResult->RebalanceMs = RebalanceMs;
		RebalanceTestResult->TargetIndicesByPart.Reset();
		RebalanceTestResult->PartProbes.Reset();
		for (FPartAssignment& Assignment : Assignments)
		{
			RebalanceTestResult->TargetIndicesByPart.Add(Assignment.PartId, MoveTemp(Assignment.TargetIndices));
			if (RebalanceTestResult->bProbeDomino)
			{
				FRebalanceTestResult::FPartProbe& Probe = RebalanceTestResult->PartProbes.Add(Assignment.PartId);
				Probe.ParticleIds = PlannedMembers.FindChecked(Assignment.PartId);
				Probe.Starts = MoveTemp(Assignment.Starts);
				Probe.Targets.Append(Assignment.Targets.GetData(), Assignment.Targets.Num());
				Probe.Settings = Assignment.Settings;
				Probe.Stats = MoveTemp(Assignment.Stats);
			}
		}
	}
#endif

	UE_LOG(LogSwarmBossManager, Display,
		TEXT("[SwarmPerf] 재분배 | %d개 생존 | %.3f ms | %s"),
		GetActiveParticleCount(), RebalanceMs, bApplied ? TEXT("완료") : TEXT("적용 실패"));

	return bApplied;
}

// T 입력 시점의 FormDefinition 가중치로 생성된 모든 부위의 생존 구체를 재분배한다.
// 현재 생존 수 합계를 초기 생성과 같은 규칙(가중치 비율 버림, 나머지는 RemainderPartId)으로 나눈 뒤 RebalanceToCounts()로 맞춘다.
// 가중치만 다시 읽으며, 도형 종류·종횡비는 마지막 초기 생성 때 보관한 설정을 그대로 사용한다.
// 부위 사이 이동은 부위 트리의 이웃끼리만 넘기며, 모든 관절의 전달이 동시에 출발한다.
// 데이터가 없거나 유효하지 않거나, 생성된 부위와 목록이 다르면 경고를 남기고 상태를 바꾸지 않은 채 false를 반환한다.
bool ASwarmBossManager::RebalancePartsFromDefinition()
{
	return RebalancePartsFromDefinition(0.0f, nullptr);
}

// 현재 가중치로 목표 개수를 계산한 뒤 재분배한다. Tick 호출은 DeltaTime과 이후 이동 여부를 주고받는다.
bool ASwarmBossManager::RebalancePartsFromDefinition(float DeltaTime, TOptional<bool>* OutMovement)
{
	if (!FormDefinition)
	{
		UE_LOG(LogSwarmBossManager, Warning, TEXT("FormDefinition is not assigned on %s."), *GetName());
		return false;
	}

	if (!ValidateFormDefinition(*FormDefinition))
	{
		return false;
	}

	// 생성 후 데이터의 부위 목록이 바뀌었다면 ISM 구성과 맞지 않으므로 다시 생성하기 전까지 재분배하지 않는다.
	bool bPartsMatch = FormDefinition->Parts.Num() == Parts.Num();

	for (const FSwarmPartDefinition& Part : FormDefinition->Parts)
	{
		bPartsMatch &= Parts.Contains(Part.PartId);
	}

	if (!bPartsMatch)
	{
		UE_LOG(LogSwarmBossManager, Warning,
			TEXT("FormDefinition %s parts differ from the generated parts of %s. Regenerate before rebalancing."),
			*FormDefinition->GetName(), *GetName());
		return false;
	}

	int32 TotalCount = 0;

	for (const FSwarmPartDefinition& Part : FormDefinition->Parts)
	{
		TotalCount += Parts.FindChecked(Part.PartId).InstanceToParticle.Num();
	}

	const TMap<ESwarmPartId, int32> PartCounts = AllocatePartCounts(*FormDefinition, TotalCount);
	TArray<TPair<ESwarmPartId, int32>> TargetCounts;
	TargetCounts.Reserve(FormDefinition->Parts.Num());

	for (const FSwarmPartDefinition& Part : FormDefinition->Parts)
	{
		TargetCounts.Emplace(Part.PartId, PartCounts.FindChecked(Part.PartId));
	}

	return RebalanceToCounts(TargetCounts, DeltaTime, OutMovement);
}

// Particles[ParticleId]에 소속 도형 기준의 TargetLocalPosition을 새 이동 목표로 저장한다.
// MoveDuration이 양수이면 초반에 빠르고 끝에서 느려지는 이차 감속 곡선으로 그 시간(초)에 도착한다.
// MoveDuration이 0이면 기존 초당 200cm 이동을 사용한다.
// 목표 배정에 성공하면 true를 반환한다. 도착해야 할 좌표가 다르면 구체 이동을 예약하고 Tick에서 실제 위치를 갱신한다.
bool ASwarmBossManager::AssignParticleTarget(int32 ParticleId, const FVector& TargetLocalPosition, float MoveDuration)
{
	if (!ParticleStore.AssignTarget(ParticleId, TargetLocalPosition, MoveDuration))
	{
		return false;
	}

	if (ParticleStore.GetParticles()[ParticleId].LocalPosition != TargetLocalPosition)
	{
		bHasPendingParticleMovement = true;
		SetActorTickEnabled(true);
	}

	return true;
}

// Targets의 좌표 수가 전체 생존 수와 같고 모든 좌표가 유효한지 먼저 확인한다.
// Particles 배열을 앞에서부터 읽으며 살아 있는 구체에 목표를 하나씩 배정한다. 각 목표는 소속 도형 기준 좌표로 해석한다.
// 모든 목표를 ReconstructionDuration초 이동으로 배정한다. 시간은 유효한 양수여야 한다.
// 입력이나 시간 검증에 실패하면 false, 배정하면 true를 반환한다.
bool ASwarmBossManager::AssignReconstructionTargets(const TArray<FVector>& Targets)
{
	if (!FMath::IsFinite(ReconstructionDuration) || ReconstructionDuration <= 0.0f
		|| Targets.Num() != GetActiveParticleCount())
	{
		return false;
	}

	// 하나라도 잘못된 좌표가 있으면 기존 목표를 그대로 둔다.
	for (const FVector& Target : Targets)
	{
		if (Target.ContainsNaN())
		{
			return false;
		}
	}

	const TArray<FSwarmParticle>& Particles = GetParticles();
	int32 TargetIndex = 0;

	for (int32 ParticleId = 0; ParticleId < Particles.Num(); ++ParticleId)
	{
		if (!Particles[ParticleId].bActive)
		{
			continue;
		}

		AssignParticleTarget(ParticleId, Targets[TargetIndex], ReconstructionDuration);
		++TargetIndex;
	}

	return true;
}

// DeltaTime초만큼 대기 중에는 플레이어 방향을 추적하고, 공격 중에는 공격 자세와 위치를 먼저 적용한다.
// 피해 구간이 닫히면 손실을 재분배한다. 구체 이동이 대기 중이고 재분배에서 이미 이동시킨 프레임이 아니면 구체 배열을 갱신한다.
// 구체 이동이 끝나면 누적한 시간을 출력한다. 공격·이동·재분배 대기와 방향 추적이 모두 필요 없으면 Tick을 끈다.
void ASwarmBossManager::Tick(float DeltaTime)
{
	Super::Tick(DeltaTime);

	const bool bTracksPlayer = HasActorBegunPlay() && !Parts.IsEmpty();
	if (AnimationComponent->IsPlaying())
	{
		ApplyAnimationFrame(AnimationComponent->AdvanceJumpAttack(DeltaTime));
	}
	else if (bTracksPlayer)
	{
		UpdateFacingTarget(DeltaTime);
	}

	TOptional<bool> RebalanceMovement;
	if (bRebalancePending && OpenDamageWindowCount == 0)
	{
		bRebalancePending = false;

		if (bAutoRebalanceOnLoss && !RebalancePartsFromDefinition(DeltaTime, &RebalanceMovement))
		{
			UE_LOG(LogSwarmBossManager, Warning, TEXT("Auto rebalance after loss failed on %s."), *GetName());
		}
	}

	if (!RebalanceMovement.IsSet() && bHasPendingParticleMovement)
	{
		UpdateParticleMovement(DeltaTime);
	}

	if (!bHasPendingParticleMovement && ParticleMovementTiming.Frames > 0)
	{
		LogParticleMovementTiming();
	}

	if (!bTracksPlayer && !AnimationComponent->IsPlaying() && !bHasPendingParticleMovement && !bRebalancePending)
	{
		SetActorTickEnabled(false);
	}
}

// 첫 번째 플레이어 Pawn의 월드 위치를 보고 DeltaTime초 동안 FacingYawSpeed를 넘지 않도록 Actor의 Yaw만 돌린다.
// 수평 방향이 없거나 이미 목표 방향이면 Actor와 자식 ISM의 Transform 갱신을 생략한다.
void ASwarmBossManager::UpdateFacingTarget(float DeltaTime)
{
	const APlayerController* Player = GetWorld()->GetFirstPlayerController();
	const APawn* TargetPawn = Player ? Player->GetPawn() : nullptr;
	if (!IsValid(TargetPawn))
	{
		return;
	}

	FVector ToPlayer = TargetPawn->GetActorLocation() - GetActorLocation();
	ToPlayer.Z = 0.0;
	if (ToPlayer.IsNearlyZero())
	{
		return;
	}

	FRotator Rotation = GetActorRotation();
	const float NextYaw = FMath::FixedTurn(Rotation.Yaw, ToPlayer.Rotation().Yaw, FacingYawSpeed * DeltaTime);
	if (FMath::IsNearlyZero(FMath::FindDeltaAngleDegrees(Rotation.Yaw, NextYaw)))
	{
		return;
	}

	Rotation.Yaw = NextYaw;
	SetActorRotation(Rotation);
}

// 피해 구간을 하나 연다. 열려 있는 동안 손실 자동 재분배를 미룬다.
void ASwarmBossManager::BeginDamageWindow()
{
	++OpenDamageWindowCount;
}

// 피해 구간을 하나 닫는다. 모두 닫혔고 재분배를 기다리는 중이면 Tick을 켜 다음 Tick에 재분배한다.
// Begin 없이 호출해도 0 아래로 내려가지 않는다.
void ASwarmBossManager::EndDamageWindow()
{
	OpenDamageWindowCount = FMath::Max(0, OpenDamageWindowCount - 1);

	if (OpenDamageWindowCount == 0 && bRebalancePending)
	{
		SetActorTickEnabled(true);
	}
}

// 절대 자세 지정. FRotator를 쿼터니언으로 바꿔 ApplyPartPose()로 넘긴다.
bool ASwarmBossManager::SetPartPose(ESwarmPartId PartId, const FRotator& Rotation)
{
	FSwarmPart* Part = Parts.Find(PartId);

	if (!Part || Rotation.ContainsNaN() || !FMath::IsFinite(Rotation.Pitch) || !FMath::IsFinite(Rotation.Yaw)
		|| !FMath::IsFinite(Rotation.Roll))
	{
		return false;
	}

	return ApplyPartPose(*Part, Rotation.Quaternion());
}

// 저장된 쿼터니언에 부모 축 기준 증분을 앞에서 곱한다(Delta * Current: 현재 자세를 적용한 뒤 Delta를 부모 축으로 더함).
bool ASwarmBossManager::AddPartPoseDelta(ESwarmPartId PartId, const FQuat& Delta)
{
	FSwarmPart* Part = Parts.Find(PartId);

	if (!Part || !IsValidPose(Delta))
	{
		return false;
	}

	return ApplyPartPose(*Part, (Delta.GetNormalized() * Part->Pose).GetNormalized());
}

FQuat ASwarmBossManager::GetPartPose(ESwarmPartId PartId) const
{
	const FSwarmPart* Part = Parts.Find(PartId);
	return Part ? Part->Pose : FQuat::Identity;
}

// 최상위 부위·잘못된 회전·ISM 없음은 거부하고 기존 자세를 유지한다. 통과하면 자세를 저장하고 부위 ISM의 상대 변환을 설정한다.
// 몸통 숙임 중 직속 다리의 자세는 공통 배치 계산에서 몸통 역회전을 합쳐 적용한다.
// 자식 부위는 부착 계층으로 함께 돌고, 구체·목표는 부위 로컬이라 함께 돈다. 바닥 높이는 기본 자세 기준이라 다시 계산하지 않는다.
// 측정: 이 호출의 동기 실행 시간만 잰다. 자식 ISM 변환 전파 같은 엔진 내부 비용이 포함되지만, 프레임 전체 비용은 따로 확인해야 한다.
bool ASwarmBossManager::ApplyPartPose(FSwarmPart& Part, const FQuat& Pose)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(Swarm_ApplyPose);

	if (Part.Definition.ParentPartId == ESwarmPartId::None || !IsValidPose(Pose) || !IsValid(Part.Instances))
	{
		return false;
	}

	const FSwarmPart* Parent = Parts.Find(Part.Definition.ParentPartId);

	if (!Parent)
	{
		return false;
	}

	Part.Pose = Pose.GetNormalized();
	if (TorsoLeanDegrees != 0.0f && Part.Definition.ParentPartId == ESwarmPartId::Torso
		&& (Part.Definition.PartId == ESwarmPartId::LeftLeg || Part.Definition.PartId == ESwarmPartId::RightLeg))
	{
		ApplyPartPlacement(/*bPreserveParticleWorldPositions=*/false);
	}
	else
	{
		const FTransform Relative = ComputeChildRelativeTransform(Part.Definition, Part.HalfExtents,
			Part.SamplingSettings.ParticleRadius, Parent->Definition.Shape, Parent->HalfExtents,
			Parent->SamplingSettings.ParticleRadius, Part.Pose);
		Part.Instances->SetRelativeLocationAndRotation(Relative.GetLocation(), Relative.GetRotation());
	}

	return true;
}

// 부위마다 현재 도형 반크기에 구체 반지름을 더한 로컬 상자를 월드로 변환해 합친다. 구는 세 축 반크기가 반지름이라 같은 식을 쓴다.
// 구체가 0개인 부위(반크기 0)는 건너뛴다. 이동 중인 구체는 잠시 이 상자 밖에 있을 수 있다.
FBox ASwarmBossManager::GetSwarmBounds() const
{
	FBox Bounds(ForceInit);

	for (const TPair<ESwarmPartId, FSwarmPart>& Pair : Parts)
	{
		const FSwarmPart& Part = Pair.Value;

		if (!IsValid(Part.Instances) || Part.HalfExtents.IsZero())
		{
			continue;
		}

		const FVector Extent = Part.HalfExtents + FVector(Part.SamplingSettings.ParticleRadius);
		Bounds += FBox(-Extent, Extent).TransformBy(Part.Instances->GetComponentTransform());
	}

	return Bounds;
}

// 월드 선분 WorldStart~WorldEnd와 월드 반지름 ProjectileRadius(cm)로 피격된 활성 구체의 ParticleId를 찾는다.
// 부위 ISM 로컬의 중심 경계와 셀로 후보를 좁힌 뒤, 현재 중심과 선분 사이의 월드 거리로 판정한다.
// 구체 피격 반지름은 10cm이며, 결과 순서는 보장하지 않는다. 선분이 점이어도 조회하며 구체 상태는 바꾸지 않는다.
TArray<int32> ASwarmBossManager::FindHitParticleIds(const FVector& WorldStart, const FVector& WorldEnd,
	double ProjectileRadius) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(Swarm_QueryHitGrid);
	TArray<int32> HitParticleIds;
	if (WorldStart.ContainsNaN() || WorldEnd.ContainsNaN() || !FMath::IsFinite(ProjectileRadius) || ProjectileRadius < 0.0)
	{
		return HitParticleIds;
	}

	constexpr double ParticleHitRadius = 10.0;
	const double HitDistance = ProjectileRadius + ParticleHitRadius;
	const double HitDistanceSquared = FMath::Square(HitDistance);
	const double CellSize = ParticleStore.GetHitGridCellSize();
	const TArray<FSwarmParticle>& Particles = ParticleStore.GetParticles();

	for (const TPair<ESwarmPartId, FSwarmPart>& Pair : Parts)
	{
		const FSwarmPartHitGrid* Grid = ParticleStore.FindPartHitGrid(Pair.Key);
		const UInstancedStaticMeshComponent* Instances = Pair.Value.Instances.Get();
		if (!Grid || Grid->Cells.IsEmpty() || !IsValid(Instances))
		{
			continue;
		}

		const FTransform& PartToWorld = Instances->GetComponentTransform();
		const FVector Scale = PartToWorld.GetScale3D().GetAbs();
		if (Scale.GetMin() <= UE_SMALL_NUMBER)
		{
			continue;
		}

		const FVector LocalStart = PartToWorld.InverseTransformPosition(WorldStart);
		const FVector LocalEnd = PartToWorld.InverseTransformPosition(WorldEnd);
		// 월드에서의 피격 거리를 부위 로컬의 축별 여유 길이로 환산한다.
		const FVector LocalExpansion = FVector(HitDistance) / Scale;
		const FBox LocalSearchBounds(LocalStart.ComponentMin(LocalEnd) - LocalExpansion,
			LocalStart.ComponentMax(LocalEnd) + LocalExpansion);
		const FBox OverlapBounds = LocalSearchBounds.Overlap(Grid->LocalCenterBounds);
		if (!OverlapBounds.IsValid)
		{
			continue;
		}

		const FIntVector MinCell = SwarmGrid::ToCell(OverlapBounds.Min, CellSize);
		const FIntVector MaxCell = SwarmGrid::ToCell(OverlapBounds.Max, CellSize);
		for (int32 X = MinCell.X; X <= MaxCell.X; ++X)
		{
			for (int32 Y = MinCell.Y; Y <= MaxCell.Y; ++Y)
			{
				for (int32 Z = MinCell.Z; Z <= MaxCell.Z; ++Z)
				{
					const TArray<int32>* CellParticleIds = Grid->Cells.Find(FIntVector(X, Y, Z));
					if (!CellParticleIds)
					{
						continue;
					}

					for (int32 ParticleId : *CellParticleIds)
					{
						const FVector WorldCenter = PartToWorld.TransformPosition(Particles[ParticleId].LocalPosition);
						const FVector ClosestPoint = FMath::ClosestPointOnSegment(WorldCenter, WorldStart, WorldEnd);
						if (FVector::DistSquared(WorldCenter, ClosestPoint) <= HitDistanceSquared)
						{
							HitParticleIds.Add(ParticleId);
						}
					}
				}
			}
		}
	}

	return HitParticleIds;
}

// 시간 지정 구체는 남은 거리가 남은 시간의 제곱에 비례하도록 이동해 초반에 빠르고 끝에서 느려진다.
// 현재 대비 다음 프레임의 남은 시간 비율을 제곱하므로, 시작 위치를 별도 저장하지 않아도 같은 이차 감속 곡선을 따른다.
// 시간 지정이 없으면 초당 200cm로 이동한다. 도착 프레임에는 목표에 정확히 맞춰 초과 이동을 막는다.
// ISM 갱신이 성공한 경우에만 중앙 데이터의 현재 위치와 남은 시간을 함께 갱신한다.
// 성공적으로 갱신한 구체 중 아직 목표에 도착하지 않은 구체가 있으면 true를 반환한다.
// Placement가 있으면 부위 Transform을 먼저 적용한 뒤, 각 구체의 최종 로컬 좌표를 해당 ISM에 반영한다.
// Placement 없이 구체만 이동한 프레임의 전체 갱신 시간을 누적한다.
// OutApplied는 모든 최종 적용에 성공했는지 받는다. 부위 전달에 실패하면 출발지에 남겨 월드 위치를 동기화한다.
bool ASwarmBossManager::UpdateParticleMovement(float DeltaTime, const FRebalancePlacement* Placement, bool* OutApplied)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(Swarm_UpdateMovement);
	constexpr float MoveSpeed = 200.0f; // cm/s
	TArray<UInstancedStaticMeshComponent*, TInlineAllocator<16>> ChangedInstances;
	bool bHasMovingParticles = false;
	bool bApplied = true;
	const bool bMeasureMovement = !Placement && UE_LOG_ACTIVE(LogSwarmBossManager, Display);
	const uint64 MovementStart = bMeasureMovement ? FPlatformTime::Cycles64() : 0;

	if (Placement)
	{
		ApplyPartTransforms(*Placement);
	}

	const TArray<FSwarmParticle>& Particles = ParticleStore.GetParticles();

	for (int32 ParticleId = 0; ParticleId < Particles.Num(); ++ParticleId)
	{
		const FSwarmParticle& Current = Particles[ParticleId];
		if (!Current.bActive)
		{
			continue;
		}

		const FSwarmParticle& Particle = Placement ? Placement->Particles[ParticleId] : Current;
		const bool bChangesPart = Current.PartId != Particle.PartId;
		const bool bPartMoved = Placement && Placement->MovedParts.Contains(Current.PartId);
		const bool bMoves = Particle.LocalPosition != Particle.TargetLocalPosition;
		if (!bPartMoved && !bChangesPart && (!bMoves || (Placement && DeltaTime == 0.0f)))
		{
			if (Placement)
			{
				ParticleStore.AssignTarget(ParticleId, Particle.TargetLocalPosition, Particle.RemainingMoveTime);
				bHasMovingParticles |= bMoves;
			}
			continue;
		}

		const FSwarmPart* Part = Parts.Find(Current.PartId);
		if (!Part || !IsValid(Part->Instances))
		{
			bApplied = false;
			continue;
		}

		UInstancedStaticMeshComponent* Instances = Part->Instances.Get();
		FTransform InstanceTransform;
		if (!Instances->GetInstanceTransform(Current.InstanceIndex, InstanceTransform, /*bWorldSpace=*/false))
		{
			bApplied = false;
			continue;
		}

		FVector NextPosition;
		float RemainingMoveTime = 0.0f;

		if (Placement && DeltaTime == 0.0f)
		{
			NextPosition = Particle.LocalPosition;
			RemainingMoveTime = Particle.RemainingMoveTime;
		}
		else if (Particle.RemainingMoveTime > 0.0f)
		{
			RemainingMoveTime = FMath::Max(0.0f, Particle.RemainingMoveTime - DeltaTime);
			if (RemainingMoveTime <= UE_SMALL_NUMBER)
			{
				NextPosition = Particle.TargetLocalPosition;
			}
			else
			{
				const double RemainingRatio = double(RemainingMoveTime) / Particle.RemainingMoveTime;
				const double MoveAlpha = 1.0 - FMath::Square(RemainingRatio);
				NextPosition = FMath::Lerp(Particle.LocalPosition, Particle.TargetLocalPosition, MoveAlpha);
			}

			if (NextPosition == Particle.TargetLocalPosition)
			{
				RemainingMoveTime = 0.0f;
			}
		}
		else
		{
			NextPosition = FMath::VInterpConstantTo(
				Particle.LocalPosition,
				Particle.TargetLocalPosition,
				DeltaTime,
				MoveSpeed);
		}

		if (bChangesPart)
		{
			if (TransferParticleToPosition(ParticleId, Particle.PartId, &NextPosition, &Particle.TargetLocalPosition))
			{
				ParticleStore.UpdateMovementProgress(ParticleId, NextPosition, RemainingMoveTime);
				bHasMovingParticles |= NextPosition != Particle.TargetLocalPosition;
				continue;
			}

			// 전달은 되돌렸으므로 기존 부위의 새 좌표계에서 원래 월드 위치를 유지한다.
			bApplied = false;
			const FTransform& PreviousWorld = Placement->PreviousWorldTransforms.FindChecked(Current.PartId);
			NextPosition = Instances->GetComponentTransform().InverseTransformPosition(
				PreviousWorld.TransformPosition(Current.LocalPosition));
			RemainingMoveTime = NextPosition == Current.TargetLocalPosition ? 0.0f
				: bPartMoved ? ReconstructionDuration : Current.RemainingMoveTime;
		}

		InstanceTransform.SetLocation(NextPosition);

		if (Instances->UpdateInstanceTransform(
			Current.InstanceIndex,
			InstanceTransform,
			/*bWorldSpace=*/false,
			/*bMarkRenderStateDirty=*/false,
			/*bTeleport=*/true))
		{
			const FVector& Target = bChangesPart ? Current.TargetLocalPosition : Particle.TargetLocalPosition;
			if (Placement && !bChangesPart)
			{
				ParticleStore.AssignTarget(ParticleId, Target, RemainingMoveTime);
			}

			ParticleStore.UpdateMovementProgress(ParticleId, NextPosition, RemainingMoveTime);
			ChangedInstances.AddUnique(Instances);
			bHasMovingParticles |= NextPosition != Target;
		}
		else
		{
			bApplied = false;
		}
	}

	for (UInstancedStaticMeshComponent* Instances : ChangedInstances)
	{
		Instances->MarkRenderStateDirty();
	}

	bHasPendingParticleMovement = bHasMovingParticles;
	if (Placement && bHasPendingParticleMovement)
	{
		SetActorTickEnabled(true);
	}

	if (bMeasureMovement && !ChangedInstances.IsEmpty())
	{
		RecordParticleMovementTiming(FPlatformTime::Cycles64() - MovementStart);
	}

	if (OutApplied)
	{
		*OutApplied = bApplied;
	}
	return bHasMovingParticles;
}

// 이번 이동 프레임의 전체 갱신 시간(TotalCycles)을 CPU 사이클 단위로 누적하고 최댓값을 기록한다.
// 부위 재배치나 구체 이전을 적용하는 프레임은 호출 측에서 제외한다.
void ASwarmBossManager::RecordParticleMovementTiming(uint64 TotalCycles)
{
	FParticleMovementTiming& Timing = ParticleMovementTiming;
	++Timing.Frames;
	Timing.TotalCycles += TotalCycles;
	Timing.PeakCycles = FMath::Max(Timing.PeakCycles, TotalCycles);
}

// 구체 이동이 끝나면 누적한 이동 프레임 수와 전체 갱신의 프레임당 평균·최대 시간(ms)을 출력한 뒤 값을 비운다.
void ASwarmBossManager::LogParticleMovementTiming()
{
	const FParticleMovementTiming& Timing = ParticleMovementTiming;
	UE_LOG(LogSwarmBossManager, Display,
		TEXT("[SwarmPerf] 구체 이동 | %d프레임 | 프레임 평균 %.3f ms | 프레임 최대 %.3f ms"),
		Timing.Frames, FPlatformTime::ToMilliseconds64(Timing.TotalCycles) / Timing.Frames,
		FPlatformTime::ToMilliseconds64(Timing.PeakCycles));

	ParticleMovementTiming = {};
}
