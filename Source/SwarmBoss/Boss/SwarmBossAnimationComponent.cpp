#include "SwarmBossAnimationComponent.h"

namespace
{
	// Alpha가 0이면 From, 1이면 To다. 몸통은 부호 있는 숙임 각도를, 양팔은 몸통 로컬 회전을 보간한다.
	FSwarmJumpAttackPose BlendJumpPoses(const FSwarmJumpAttackPose& From, const FSwarmJumpAttackPose& To, float Alpha)
	{
		FSwarmJumpAttackPose Pose;
		Pose.TorsoLeanDegrees = FMath::Lerp(From.TorsoLeanDegrees, To.TorsoLeanDegrees, Alpha);
		Pose.LeftArmRotation = FQuat::Slerp(From.LeftArmRotation.Quaternion(), To.LeftArmRotation.Quaternion(), Alpha).Rotator();
		Pose.RightArmRotation = FQuat::Slerp(From.RightArmRotation.Quaternion(), To.RightArmRotation.Quaternion(), Alpha).Rotator();
		return Pose;
	}
}

// 전조부터 착지까지의 초기 키를 채운다. 각 값은 에디터에서 수정하고, 재생 시간은 Manager Tick에서 전달받는다.
USwarmBossAnimationComponent::USwarmBossAnimationComponent()
{
	PrimaryComponentTick.bCanEverTick = false;

	Anticipation.DurationFromPrevious = 0.5f;
	Anticipation.Pose.TorsoLeanDegrees = 30.0f;
	Anticipation.Pose.LeftArmRotation = FRotator(-40.0, 0.0, 0.0);
	Anticipation.Pose.RightArmRotation = FRotator(-40.0, 0.0, 0.0);

	ArmsForward.DurationFromPrevious = 0.15f;
	ArmsForward.Pose.TorsoLeanDegrees = -12.0f;
	ArmsForward.Pose.LeftArmRotation = FRotator(70.0, 0.0, 0.0);
	ArmsForward.Pose.RightArmRotation = FRotator(70.0, 0.0, 0.0);

	ArmsOverhead.DurationFromPrevious = 0.4f;
	ArmsOverhead.Pose.TorsoLeanDegrees = -20.0f;
	ArmsOverhead.Pose.LeftArmRotation = FRotator(165.0, 0.0, 0.0);
	ArmsOverhead.Pose.RightArmRotation = FRotator(165.0, 0.0, 0.0);

	Landing.DurationFromPrevious = 0.2f;
	Landing.Pose.TorsoLeanDegrees = 105.0f;
	Landing.Pose.LeftArmRotation = FRotator(145.0, 28.0, 0.0);
	Landing.Pose.RightArmRotation = FRotator(145.0, -28.0, 0.0);
}

// Actor의 월드 시작 위치와 확정된 착지점, 현재 몸통·팔 자세를 저장한 뒤 전조부터 재생한다.
// 이미 재생 중이거나 이동·시간·자세 설정이 유효하지 않으면 상태를 유지하고 false를 반환한다.
bool USwarmBossAnimationComponent::StartJumpAttack(const FVector& Location, const FVector& TargetLandingLocation,
	const FSwarmJumpAttackPose& CurrentPose)
{
	if (bPlaying || Location.ContainsNaN() || TargetLandingLocation.ContainsNaN() || !FMath::IsFinite(JumpHeight) || JumpHeight < 0.0f
		|| !FMath::IsFinite(LandingHoldDuration) || LandingHoldDuration < 0.0f
		|| !FMath::IsFinite(RecoveryDuration) || RecoveryDuration <= 0.0f)
	{
		return false;
	}

	float TotalDuration = LandingHoldDuration + RecoveryDuration;
	for (const FSwarmJumpAttackKey* Key : {&Anticipation, &ArmsForward, &ArmsOverhead, &Landing})
	{
		if (!FMath::IsFinite(Key->DurationFromPrevious) || Key->DurationFromPrevious <= 0.0f
			|| !FMath::IsFinite(Key->Pose.TorsoLeanDegrees) || Key->Pose.LeftArmRotation.ContainsNaN()
			|| Key->Pose.RightArmRotation.ContainsNaN())
		{
			return false;
		}

		TotalDuration += Key->DurationFromPrevious;
	}

	if (!FMath::IsFinite(TotalDuration))
	{
		return false;
	}

	StartLocation = Location;
	LandingLocation = TargetLandingLocation;
	StartPose = CurrentPose;
	ElapsedTime = 0.0f;
	bPlaying = true;
	return true;
}

// 재생 중에만 호출한다. DeltaTime초 진행해 Actor 월드 위치와 부위 자세를 반환한다.
// 도약부터 저장된 착지점까지 포물선으로 이동하고, 착지 시간을 처음 통과한 프레임에만 bJustLanded를 켠다.
// 한 프레임이 착지 구간을 건너뛰어도 착지 자세를 먼저 적용할 수 있도록 그 프레임을 착지 시간에서 멈춘다.
FSwarmJumpAttackFrame USwarmBossAnimationComponent::AdvanceJumpAttack(float DeltaTime)
{
	const float TakeoffTime = Anticipation.DurationFromPrevious;
	const float LandingTime = TakeoffTime + ArmsForward.DurationFromPrevious + ArmsOverhead.DurationFromPrevious
		+ Landing.DurationFromPrevious;
	const float RecoveryStart = LandingTime + LandingHoldDuration;
	const float EndTime = RecoveryStart + RecoveryDuration;

	FSwarmJumpAttackFrame Frame;
	const float NextTime = FMath::Min(ElapsedTime + DeltaTime, EndTime);
	Frame.bJustLanded = ElapsedTime < LandingTime && NextTime >= LandingTime;
	ElapsedTime = Frame.bJustLanded ? LandingTime : NextTime;

	const float FlightAlpha = FMath::Clamp((ElapsedTime - TakeoffTime) / (LandingTime - TakeoffTime), 0.0f, 1.0f);
	const float Height = 4.0f * JumpHeight * FlightAlpha * (1.0f - FlightAlpha);
	Frame.ActorLocation = FMath::Lerp(StartLocation, LandingLocation, FlightAlpha);
	Frame.ActorLocation.Z += Height;

	float KeyStart = 0.0f;
	const FSwarmJumpAttackPose* PreviousPose = &StartPose;
	for (const FSwarmJumpAttackKey* Key : {&Anticipation, &ArmsForward, &ArmsOverhead, &Landing})
	{
		const float KeyEnd = KeyStart + Key->DurationFromPrevious;
		if (ElapsedTime <= KeyEnd)
		{
			const float Alpha = FMath::Clamp((ElapsedTime - KeyStart) / Key->DurationFromPrevious, 0.0f, 1.0f);
			Frame.Pose = BlendJumpPoses(*PreviousPose, Key->Pose, Alpha);
			return Frame;
		}

		KeyStart = KeyEnd;
		PreviousPose = &Key->Pose;
	}

	const float RecoveryAlpha = FMath::Clamp((ElapsedTime - RecoveryStart) / RecoveryDuration, 0.0f, 1.0f);
	Frame.Pose = BlendJumpPoses(Landing.Pose, FSwarmJumpAttackPose{}, RecoveryAlpha);
	bPlaying = ElapsedTime < EndTime;
	return Frame;
}

// 전조부터 복귀까지 Manager가 공격 자세를 계속 갱신해야 하면 true를 반환한다.
bool USwarmBossAnimationComponent::IsPlaying() const
{
	return bPlaying;
}

// 정지 자세 미리보기에서 실제 공격과 동일하게 적용할 착지 키를 반환한다.
const FSwarmJumpAttackPose& USwarmBossAnimationComponent::GetLandingPose() const
{
	return Landing.Pose;
}

// 부위를 새로 생성할 때 기존 점프 공격의 재생 상태를 종료한다.
void USwarmBossAnimationComponent::StopJumpAttack()
{
	bPlaying = false;
}
