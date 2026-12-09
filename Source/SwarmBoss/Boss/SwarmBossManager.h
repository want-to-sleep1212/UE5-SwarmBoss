#pragma once

#include "GameFramework/Actor.h"
#include "Boss/SwarmFormDefinition.h"
#include "Swarm/SwarmParticleStore.h"
#include "Swarm/SwarmShapeSampler.h"
#include "Swarm/SwarmTargetAssigner.h"
#include "SwarmBossManager.generated.h"

class UInstancedStaticMeshComponent;
class UPrimitiveComponent;
class UStaticMesh;
class USwarmFormDefinition;
class USwarmBossAnimationComponent;
struct FSwarmJumpAttackFrame;
struct FSwarmJumpAttackPose;

// 초기 생성할 부위와 해당 ISM 컴포넌트 기준의 구체 중심 좌표 목록.
struct FSwarmPartPlacement
{
	ESwarmPartId PartId;
	TConstArrayView<FVector> LocalPositions;
};

// 부위 하나의 ISM과 인스턴스 번호를 중앙 ParticleId로 바꾸는 배열.
USTRUCT()
struct FSwarmPart
{
	GENERATED_BODY()

	UPROPERTY()
	TObjectPtr<UInstancedStaticMeshComponent> Instances;

	TArray<int32> InstanceToParticle;

	// 마지막 초기 생성에 사용한 도형·간격 설정. 재분배 시 개수만 바꿔 목표 좌표를 생성한다.
	FSwarmSamplingSettings SamplingSettings;

	// 최초 배치에 쓴 부위 ISM 로컬 목표점, 같은 샘플에서 남은 유효점, 도형 크기·확장 비율.
	FSwarmSamplingResult InitialTargets;

	// 마지막 초기 생성에 사용한 부위 정의 복사본. 부모·연결점·Gap·회전으로 이 ISM의 위치를 계산한다.
	// 생성 후 에셋이 바뀌어도 재분배 위치 계산이 생성 당시 구성과 어긋나지 않도록 복사해 둔다.
	FSwarmPartDefinition Definition;

	// 현재 목표 배치의 도형 반크기(cm, 구 중심 허용 영역). 구는 세 축 모두 반지름이며, 구체가 0개면 0이다.
	FVector HalfExtents = FVector::ZeroVector;

	// 현재 자세. 기본 회전(Definition.RelativeRotation)에 더하는 회전이며 축은 부모 부위 로컬 기준이다.
	// 관절 피벗(이 부위의 (0, 0, ChildAnchor.Z) 점)을 중심으로 돈다. 최상위 부위는 항상 회전 없음이다.
	// 재분배에서는 유지하고, GenerateInitialParts()로 전체를 다시 만들 때 초기화한다.
	FQuat Pose = FQuat::Identity;
};

/** 중앙 구체 저장소와 부위별 ISM을 소유하고, 구체 생성·제거·목표 배정·이동을 처리한다. */
UCLASS()
class SWARMBOSS_API ASwarmBossManager : public AActor
{
	GENERATED_BODY()

public:
	ASwarmBossManager();

	bool GenerateInitialParts();

	// 초기 생성에 사용할 형태 데이터를 바꾼다. 이미 생성된 구체는 그대로 두고 다음 GenerateInitialParts()부터 적용한다.
	void SetFormDefinition(USwarmFormDefinition* NewFormDefinition);

	bool RemoveInstance(const UPrimitiveComponent* HitComponent, int32 InstanceIndex);

	// 이 Manager의 중앙 배열 인덱스인 ParticleIds로 활성 구체를 제거하고 실제 제거한 수를 반환한다.
	int32 RemoveHitParticles(TConstArrayView<int32> ParticleIds);
	bool TransferParticle(int32 ParticleId, ESwarmPartId DestinationPartId);

	int32 TransferParticlesToTargets(ESwarmPartId SourcePartId, ESwarmPartId DestinationPartId,
		TConstArrayView<FVector> TargetLocalPositions);

	bool RebalanceParts(ESwarmPartId FirstPartId, ESwarmPartId SecondPartId, int32 FirstWeight, int32 SecondWeight);

	// 현재 FormDefinition의 AllocationWeight로 모든 부위의 생존 구체를 재분배한다. 나머지는 RemainderPartId 부위가 받는다.
	bool RebalancePartsFromDefinition();

	bool AssignParticleTarget(int32 ParticleId, const FVector& TargetLocalPosition, float MoveDuration = 0.0f);
	bool AssignReconstructionTargets(const TArray<FVector>& Targets);

	int32 GetActiveParticleCount() const;
	const TArray<FSwarmParticle>& GetParticles() const;
	UInstancedStaticMeshComponent* GetPartInstances(ESwarmPartId PartId) const;

	// 부위 생성·재분배에 쓰는 샘플링 시드. 부위마다 달라 좌우 같은 도형도 다른 배치가 나온다.
	static int32 GetPartSamplingSeed(ESwarmPartId PartId);

	// 중앙 Particles 배열 순서대로 지정 부위의 활성 구체를 최대 MaxCount개 선택해 ParticleId 목록을 반환한다.
	TArray<int32> SelectPartParticleIds(ESwarmPartId PartId, int32 MaxCount) const;

	// 여러 프레임에 걸쳐 구체를 지우는 피해(관통 투사체 등)가 시작·끝날 때 호출한다. 열린 구간이 하나라도 있으면
	// 손실 자동 재분배를 미루고, 모두 닫힌 다음 Tick에 모인 손실을 한 번에 재분배한다. Begin마다 End를 정확히 한 번 호출해야 한다.
	void BeginDamageWindow();
	void EndDamageWindow();
	int32 GetOpenDamageWindowCount() const { return OpenDamageWindowCount; }

	// 손실로 자동 재분배를 기다리는 중이면 true.
	bool IsRebalancePending() const { return bRebalancePending; }

	// 손실 자동 재분배를 켜거나 끈다. 끄면 이미 기다리던 재분배도 취소한다.
	void SetAutoRebalanceOnLoss(bool bEnabled)
	{
		bAutoRebalanceOnLoss = bEnabled;
		bRebalancePending &= bEnabled;
	}

	// PartId 부위의 자세를 Rotation으로 바꾼다(절대 지정, 부모 부위 로컬 축 기준, 기본 회전에 더함).
	// 없는 부위, 최상위 부위, NaN·무한대 회전은 거부하고 기존 자세를 유지한 채 false를 반환한다.
	bool SetPartPose(ESwarmPartId PartId, const FRotator& Rotation);

	// PartId 부위의 현재 자세에 부모 부위 로컬 축 기준 증분 Delta를 더한다. NewPose = (Delta * CurrentPose).GetNormalized().
	// 키 입력처럼 축을 섞어 여러 번 돌릴 때 쓴다. FRotator 각도를 더하는 방식은 축을 섞으면 의미가 달라지므로 쓰지 않는다.
	// 거부 조건과 실패 시 동작은 SetPartPose()와 같다.
	bool AddPartPoseDelta(ESwarmPartId PartId, const FQuat& Delta);

	// PartId 부위의 현재 자세. 없는 부위는 회전 없음을 반환한다.
	FQuat GetPartPose(ESwarmPartId PartId) const;

	// ViewingPlayer의 Pawn이 서 있던 지점을 양손 목표로 삼아 점프 공격을 시작하고, 착지 시 그 플레이어의 카메라를 흔든다.
	bool StartJumpAttack(APlayerController* ViewingPlayer);

	// 모든 부위의 현재 도형(반크기 + 구체 반지름)을 감싸는 월드 AABB. 구체가 없으면 유효하지 않은 상자를 반환한다.
	// 피해 구간을 연 투사체가 보스를 벗어났는지 판단할 때 쓴다. 구체를 하나씩 보지 않으므로 부위 수만큼만 계산한다.
	FBox GetSwarmBounds() const;

	// 월드 이동 선분에 닿은 활성 구체의 ParticleId 목록을 반환한다. ProjectileRadius는 월드 반지름(cm)이다.
	TArray<int32> FindHitParticleIds(const FVector& WorldStart, const FVector& WorldEnd, double ProjectileRadius) const;

	virtual void Tick(float DeltaTime) override;

protected:
	virtual void BeginPlay() override;

private:
	friend class FSwarmManagerBehaviorTest;
	friend class FSwarmParticleHitGridTest;
	friend class FSwarmParticleHitQueryTest;
	friend class FSwarmProjectileTest;
	friend class FSwarmNeighborTransferTest;
	friend class FSwarmAutoRebalanceTest;
	friend class FSwarmJointPoseTest;
	friend class FSwarmLandingPoseTest;
	friend class FSwarmLandingTargetTest;
	friend class FSwarmFacingTest;

#if WITH_DEV_AUTOMATION_TESTS
	friend struct FSwarmRebalanceAssignmentTest;

	// 테스트에서 같은 입력으로 직렬·병렬을 실행하고 부위별 목표 인덱스와 경과 시간을 읽는다.
	struct FRebalanceTestResult
	{
		struct FPartProbe
		{
			TArray<int32> ParticleIds;
			TArray<FVector> Starts;
			TArray<FVector> Targets;
			FSwarmAssignSettings Settings;
			FSwarmAssignStats Stats;
		};

		TMap<ESwarmPartId, TArray<int32>> TargetIndicesByPart;
		TMap<ESwarmPartId, FPartProbe> PartProbes;
		double AssignmentMs = 0.0;
		double RebalanceMs = 0.0;
		bool bForceSingleThread = false;
		bool bProbeDomino = false;
		bool bDetailedDominoProbe = false;
		bool bProfileFindWithin = false;
		bool bRecordAssignment = true;
		ESwarmDominoSearch DominoSearch = FSwarmAssignSettings{}.DominoSearch;
	};

	FRebalanceTestResult* RebalanceTestResult = nullptr;
	// 다음 재분배 입력을 저장할 때까지 모아 둔 제거 구체의 당시 부위와 ParticleStore 인덱스.
	TArray<TPair<ESwarmPartId, int32>> PendingDominoHitParticles;
#endif

	struct FRebalancePlacement
	{
		TMap<ESwarmPartId, FVector> HalfExtents;
		TMap<ESwarmPartId, FTransform> RelativeTransforms;
		TMap<ESwarmPartId, FTransform> WorldTransforms;
		TMap<ESwarmPartId, FTransform> PreviousWorldTransforms;
		TSet<ESwarmPartId> MovedParts;
		TArray<FSwarmParticle> Particles;
	};

	// 배치 확정 이후 구체가 이동한 프레임의 비용을 모아, 이동이 끝날 때 한 번만 출력한다.
	struct FParticleMovementTiming
	{
		int32 Frames = 0;
		uint64 TotalCycles = 0;
		uint64 PeakCycles = 0;
	};

	// 재구성 목표를 배정한 시점부터 도착까지의 게임 시간(초). 변경한 값은 다음 목표 배정부터 적용한다.
	UPROPERTY(EditAnywhere, Category="Swarm|Movement", meta=(ClampMin="0.01", UIMin="0.01", Units="s"))
	float ReconstructionDuration = 0.8f;

	bool InitializeParticles(TConstArrayView<FSwarmPartPlacement> Placements, double ParticleRadius);
	void AddPartParticles(const FSwarmPartPlacement& Placement, double ParticleRadius);
	void ResetParticles(int32 ExpectedParticleCount, double ParticleRadius);

	bool ValidateFormDefinition(const USwarmFormDefinition& Definition) const;
	void SyncPartInstances(const USwarmFormDefinition& Definition);
	void ApplyPartPlacement(bool bPreserveParticleWorldPositions);
	void CalculatePartPlacement(FRebalancePlacement& Placement) const;
	void CalculatePartRelativeTransforms(FRebalancePlacement& Placement, const FSwarmJumpAttackPose* PoseOverride = nullptr) const;
	FTransform CalculatePartWorldTransform(ESwarmPartId PartId, const FTransform& RootWorld, FRebalancePlacement& Placement) const;
	bool CalculateJumpLandingLocation(const FVector& TargetLocation, const FRotator& LandingRotation, FVector& OutLandingLocation) const;
	void ApplyLandingPosePreview();
	bool HasJumpAttackParts() const;
	void ApplyJumpAttackPose(const FSwarmJumpAttackPose& Pose);
	void ApplyAnimationFrame(const FSwarmJumpAttackFrame& Frame);
	void UpdateFacingTarget(float DeltaTime);
	void ApplyPartTransforms(const FRebalancePlacement& Placement);
	bool PrepareRebalanceParticles(FRebalancePlacement& Placement, const TMap<int32, ESwarmPartId>& Destinations) const;
	bool RebalanceToCounts(TConstArrayView<TPair<ESwarmPartId, int32>> PartTargetCounts,
		float DeltaTime = 0.0f, TOptional<bool>* OutMovement = nullptr);
	bool RebalancePartsFromDefinition(float DeltaTime, TOptional<bool>* OutMovement);
	bool TransferParticleToPosition(int32 ParticleId, ESwarmPartId DestinationPartId,
		const FVector* FinalLocalPosition, const FVector* FinalLocalTarget);

	FVector GetJointWorldLocation(ESwarmPartId FirstPartId, ESwarmPartId SecondPartId,
		const FRebalancePlacement* Placement = nullptr) const;

	// Part의 자세 검사를 마친 Pose를 저장하고, 그 부위 ISM의 상대 위치·회전 하나만 다시 설정한다. 자식 부위는 부착 계층으로 따라 돈다.
	bool ApplyPartPose(FSwarmPart& Part, const FQuat& Pose);
	TArray<int32> SelectParticlesNearest(ESwarmPartId PartId, const FVector& WorldPoint, int32 MaxCount,
		const TSet<int32>& ExcludedParticleIds) const;

	FSwarmPart* FindPartByComponent(const UPrimitiveComponent* HitComponent);
	bool UpdateParticleMovement(float DeltaTime, const FRebalancePlacement* Placement = nullptr, bool* OutApplied = nullptr);
	void RecordParticleMovementTiming(uint64 TotalCycles);
	void LogParticleMovementTiming();

	// 초기 생성할 부위의 도형·종횡비·배분 가중치를 담은 형태 데이터. 비어 있으면 생성하지 않는다.
	// 부위별 ISM은 생성 시점에 이 데이터의 부위 목록대로 만들어진다.
	UPROPERTY(EditAnywhere, Category="Swarm|Generation")
	TObjectPtr<USwarmFormDefinition> FormDefinition;

	// Play 시작 시 생성할 전체 구체 수. FormDefinition의 가중치 비율로 나누고 정수 배분의 나머지는 잔여 수신 부위에 배정한다.
	UPROPERTY(EditAnywhere, Category="Swarm|Generation", meta=(ClampMin="0", ClampMax="10000"))
	int32 InitialParticleCount = 90;

	// 부위 도형 크기를 정하는 배치 계수 k(필요 부피 = 구체 수 × 간격³ / k). 클수록 도형이 작아져 구체가 촘촘해진다.
	// 너무 크면 샘플링이 실패하거나 도형이 확장된다. 다음 GenerateInitialParts()부터 적용하며, 재분배는 생성 때 값을 유지한다.
	UPROPERTY(EditAnywhere, Category="Swarm|Generation", meta=(ClampMin="0.05", ClampMax="0.7"))
	float PackingCoefficient = 0.5f;

	// 대기 중 첫 번째 플레이어를 향해 돌 수 있는 최대 수평 회전 속도(도/초).
	UPROPERTY(EditAnywhere, Category="Swarm|Movement", meta=(ClampMin="0"))
	float FacingYawSpeed = 120.0f;

	// Play에서 초기 생성 직후 Actor를 이동시키지 않고 점프 공격의 착지 자세를 적용한다.
	UPROPERTY(EditInstanceOnly, Category="Swarm|Landing Preview")
	bool bPreviewLandingPose = false;

	UPROPERTY(VisibleAnywhere, Category="Swarm|Jump Attack")
	TObjectPtr<USwarmBossAnimationComponent> AnimationComponent;
	TWeakObjectPtr<APlayerController> JumpAttackViewer;

	// 현재 적용 중인 고관절 기준 몸통 숙임 각도. 생성 시 초기화하고, 재분배 시 새 부위 크기로 다시 적용한다.
	float TorsoLeanDegrees = 0.0f;

	// 구체를 잃으면(RemoveInstance 성공) 다음 Tick에 RebalancePartsFromDefinition()을 자동으로 호출한다.
	// 피해 구간이 열려 있으면 모두 닫힐 때까지 미룬다. 끄면 T 입력 등으로 직접 호출할 때만 재분배한다.
	UPROPERTY(EditAnywhere, Category="Swarm|Rebalance")
	bool bAutoRebalanceOnLoss = true;

	// 먼 이동 기준 = 구체 중심 최소 간격 d × 이 값. 이보다 먼 배정은 도미노로 고치며, 고친 사슬 안 이동은 모두 이 기준 이내다.
	UPROPERTY(EditAnywhere, Category="Swarm|Rebalance", meta=(ClampMin="0.5", ClampMax="10"))
	float LongMoveThresholdScale = 2.0f;

	// 재분배 때 부위마다 도미노 고치기를 시도할 최대 수. 시간 상한용이며 넘는 먼 이동은 그리디 결과 그대로 둔다. 0이면 고치지 않는다.
	UPROPERTY(EditAnywhere, Category="Swarm|Rebalance", meta=(ClampMin="0", ClampMax="1000"))
	int32 MaxLongMoveRepairs = 200;

	// 재분배 샘플링에서 활성점 하나마다 시험할 후보 수(Bridson의 k). 초기 생성은 샘플링 설정 값(30)을 그대로 쓴다.
	// 줄이면 샘플링이 빨라지는 대신 배치가 약간 덜 촘촘해질 수 있다(재분배마다 몸 전체를 다시 샘플링하는 비용 절감용).
	UPROPERTY(EditAnywhere, Category="Swarm|Rebalance", meta=(ClampMin="1", ClampMax="100"))
	int32 RebalanceCandidatesPerPoint = 15;

	// 손실 후 아직 재분배하지 않았으면 true. 열린 피해 구간 수가 0이 된 뒤 Tick에서 처리하고 지운다.
	bool bRebalancePending = false;
	int32 OpenDamageWindowCount = 0;

	// 배정이나 재분배로 아직 목표 로컬 좌표에 도착하지 않은 구체의 이동을 다음 Tick에서 갱신한다.
	bool bHasPendingParticleMovement = false;
	FParticleMovementTiming ParticleMovementTiming;

	FSwarmParticleStore ParticleStore;

	// 마지막으로 생성한 부위별 ISM과 대응표. GenerateInitialParts()가 FormDefinition의 부위 목록과 일치시킨다.
	UPROPERTY()
	TMap<ESwarmPartId, FSwarmPart> Parts;

	// 모든 부위 ISM에 지정할 구체 메시(/Engine/BasicShapes/Sphere).
	UPROPERTY()
	TObjectPtr<UStaticMesh> SphereMesh;
};
