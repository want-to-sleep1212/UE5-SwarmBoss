#pragma once

#include "Components/ActorComponent.h"
#include "SwarmBossAnimationComponent.generated.h"

USTRUCT()
struct FSwarmJumpAttackPose
{
	GENERATED_BODY()

	// 고관절 축 기준 몸통 숙임 각도. 양수는 앞으로, 음수는 뒤로 기울인다.
	UPROPERTY(EditAnywhere, Category="Pose", meta=(Units="deg"))
	float TorsoLeanDegrees = 0.0f;

	// 기본 자세에 더할 몸통 로컬 기준 팔 회전.
	UPROPERTY(EditAnywhere, Category="Pose")
	FRotator LeftArmRotation = FRotator::ZeroRotator;

	UPROPERTY(EditAnywhere, Category="Pose")
	FRotator RightArmRotation = FRotator::ZeroRotator;
};

USTRUCT()
struct FSwarmJumpAttackKey
{
	GENERATED_BODY()

	// 직전 키의 자세에서 이 키의 자세에 도달하기까지 걸리는 시간.
	UPROPERTY(EditAnywhere, Category="Key", meta=(ClampMin="0.01", Units="s"))
	float DurationFromPrevious = 0.2f;

	UPROPERTY(EditAnywhere, Category="Key")
	FSwarmJumpAttackPose Pose;
};

struct FSwarmJumpAttackFrame
{
	FVector ActorLocation = FVector::ZeroVector;
	FSwarmJumpAttackPose Pose;
	bool bJustLanded = false;
};

// 점프 공격의 이동과 키 자세를 평가한다. 실제 Actor와 ISM에는 Manager가 적용한다.
UCLASS()
class SWARMBOSS_API USwarmBossAnimationComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	USwarmBossAnimationComponent();
	bool StartJumpAttack(const FVector& Location, const FVector& TargetLandingLocation, const FSwarmJumpAttackPose& CurrentPose);
	FSwarmJumpAttackFrame AdvanceJumpAttack(float DeltaTime);
	bool IsPlaying() const;
	const FSwarmJumpAttackPose& GetLandingPose() const;
	void StopJumpAttack();

private:
	friend class FSwarmLandingPoseTest;

	UPROPERTY(EditAnywhere, Category="Swarm|Jump Attack")
	FSwarmJumpAttackKey Anticipation;

	// 도약 직후 팔이 앞으로 지나가는 중간 자세.
	UPROPERTY(EditAnywhere, Category="Swarm|Jump Attack")
	FSwarmJumpAttackKey ArmsForward;

	UPROPERTY(EditAnywhere, Category="Swarm|Jump Attack")
	FSwarmJumpAttackKey ArmsOverhead;

	UPROPERTY(EditAnywhere, Category="Swarm|Jump Attack")
	FSwarmJumpAttackKey Landing;

	UPROPERTY(EditAnywhere, Category="Swarm|Jump Attack", meta=(ClampMin="0", Units="cm"))
	float JumpHeight = 440.0f;

	UPROPERTY(EditAnywhere, Category="Swarm|Jump Attack", meta=(ClampMin="0", Units="s"))
	float LandingHoldDuration = 0.18f;

	UPROPERTY(EditAnywhere, Category="Swarm|Jump Attack", meta=(ClampMin="0.01", Units="s"))
	float RecoveryDuration = 0.45f;

	FVector StartLocation = FVector::ZeroVector;
	FVector LandingLocation = FVector::ZeroVector;
	FSwarmJumpAttackPose StartPose;
	float ElapsedTime = 0.0f;
	bool bPlaying = false;
};
