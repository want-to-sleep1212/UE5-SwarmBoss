#include "CoreMinimal.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Boss/SwarmBossManager.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Engine/World.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"

struct FSwarmRebalanceAssignmentTest
{
	using FResult = ASwarmBossManager::FRebalanceTestResult;

	// 시작 개수 Count와 형태 Definition을 지정한 매니저를 만든다. 테스트가 직접 생성하고 재분배할 때까지 자동 처리를 끈다.
	static ASwarmBossManager* SpawnBoss(UWorld& World, USwarmFormDefinition& Definition, int32 Count)
	{
		ASwarmBossManager* Boss = World.SpawnActor<ASwarmBossManager>();
		if (Boss)
		{
			Boss->SetFormDefinition(&Definition);
			Boss->InitialParticleCount = Count;
			Boss->SetAutoRebalanceOnLoss(false);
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
};

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSwarmParallelAssignmentTest, "SwarmBoss.Stage2.ParallelRebalanceAssignment",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

// 실제 재분배 경로에서 구체별 목표, 빈 부위와 실패 시 상태 보존을 검증한다.
bool FSwarmParallelAssignmentTest::RunTest(const FString& Parameters)
{
	return FSwarmRebalanceAssignmentTest::Verify(*this);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSwarmAssignmentBenchmark, "SwarmBoss.Performance.RebalancePartAssignment",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::PerfFilter)

// 같은 에디터 빌드에서 고정 피격으로 직렬·병렬 재분배의 경과 시간을 비교한다.
bool FSwarmAssignmentBenchmark::RunTest(const FString& Parameters)
{
	return FSwarmRebalanceAssignmentTest::Benchmark(*this);
}

#endif
