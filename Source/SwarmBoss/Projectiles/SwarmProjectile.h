#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "SwarmProjectile.generated.h"

class ASwarmBossManager;
class UStaticMeshComponent;

/**
 * 플레이어가 쏘는 관통 구체 투사체. 겉모습 반지름과 충돌 반지름이 같다.
 * WorldStatic·WorldDynamic은 월드 Sweep으로 검사하고, 군체는 발사 시 받은 보스의 피격 격자로 조회한다.
 * 벽에 닿으면 그때의 투사체 중심까지만 군체를 조회하고 사라진다. 그 전까지는 맞은 구체를 제거하며 관통한다.
 * 보스를 처음 맞히면 그 Manager의 피해 구간을 열고, 보스 경계 상자를 벗어나거나 투사체가 사라질 때 닫는다.
 * 그래서 한 발이 여러 프레임에 걸쳐 지운 구체는 한 번의 재분배로 묶인다.
 */
UCLASS()
class SWARMBOSS_API ASwarmProjectile : public AActor
{
	GENERATED_BODY()

public:
	ASwarmProjectile();

	// 생성 직후 발사 방향, 속도(cm/s), 반지름(cm), 조회할 보스를 정한다. InTargetBoss는 비어 있어도 된다.
	void Launch(const FVector& Direction, float Speed, float InRadius, ASwarmBossManager* InTargetBoss);

	// DeltaTime만큼 이동하면서 그 구간에 닿은 구체를 제거한다. 벽에 닿아 사라졌으면 true를 반환한다.
	// Tick이 호출하며, 자동 테스트에서 직접 호출해 시간 진행을 흉내 낸다.
	bool Advance(float DeltaTime);

	virtual void Tick(float DeltaTime) override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void Destroyed() override;

	// 발사 후 지금까지 제거한 구체 수의 합계.
	int32 GetTotalRemovedCount() const { return TotalRemovedCount; }

private:
	UPROPERTY(VisibleAnywhere, Category="Projectile")
	TObjectPtr<UStaticMeshComponent> Mesh;

	FVector Velocity = FVector::ZeroVector;
	float Radius = 0.0f;
	int32 TotalRemovedCount = 0;

	TWeakObjectPtr<ASwarmBossManager> TargetBoss;
	bool bDamageWindowOpen = false;
	int32 RemovedBeforeDamageWindow = 0;
	int32 DamageWindowHitTicks = 0;
	uint64 DamageWindowHitCycles = 0;
	uint64 DamageWindowPeakHitCycles = 0;

	// 이 투사체가 연 피해 구간을 닫고 피격 처리 시간을 한 줄로 출력한다.
	void CloseDamageWindow();
};
