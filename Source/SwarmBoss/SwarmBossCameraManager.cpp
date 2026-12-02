// Copyright Epic Games, Inc. All Rights Reserved.


#include "SwarmBossCameraManager.h"
#include "Engine/World.h"

// 플레이어 카메라의 상하 시선 범위를 지정한다.
ASwarmBossCameraManager::ASwarmBossCameraManager()
{
	// set the min/max pitch
	ViewPitchMin = -70.0f;
	ViewPitchMax = 80.0f;
}

// 착지 효과가 시작된 게임 시간(초)을 기록한다. 이후 카메라 갱신에서만 화면을 움직인다.
void ASwarmBossCameraManager::PlayJumpLandingShake()
{
	LandingShakeStartedAt = GetWorld()->GetTimeSeconds();
}

// 기존 카메라 효과를 적용한 뒤 착지 반동을 화면의 좌우 방향, 월드 높이와 시선 Pitch에 더한다.
// 착지 후 경과 시간에 따라 감쇠하며, 좌우 방향은 카메라가 수평으로 바라보는 방향을 기준으로 한다.
void ASwarmBossCameraManager::ApplyCameraModifiers(float DeltaTime, FMinimalViewInfo& InOutPOV)
{
	Super::ApplyCameraModifiers(DeltaTime, InOutPOV);

	if (LandingShakeStartedAt < 0.0)
	{
		return;
	}

	constexpr double Duration = 0.24;
	const double Alpha = (GetWorld()->GetTimeSeconds() - LandingShakeStartedAt) / Duration;
	if (Alpha >= 1.0)
	{
		LandingShakeStartedAt = -1.0;
		return;
	}

	const double Fade = FMath::Square(1.0 - Alpha);
	const double VerticalRecoil = -FMath::Sin(UE_TWO_PI * Alpha) * Fade;
	const double LateralRecoil = FMath::Sin(1.5 * UE_TWO_PI * Alpha) * Fade;
	const FVector CameraRight = FRotationMatrix(FRotator(0.0, InOutPOV.Rotation.Yaw, 0.0)).GetUnitAxis(EAxis::Y);

	InOutPOV.Location += CameraRight * (15.0 * LateralRecoil);
	InOutPOV.Location.Z += 24.0 * VerticalRecoil;
	InOutPOV.Rotation.Pitch += 3.5 * VerticalRecoil;
}
