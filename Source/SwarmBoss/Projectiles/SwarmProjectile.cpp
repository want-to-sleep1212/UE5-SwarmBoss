#include "Projectiles/SwarmProjectile.h"

#include "Boss/SwarmBossManager.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/PlatformTime.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "SwarmBoss.h"
#include "UObject/ConstructorHelpers.h"

namespace
{
	// 발사 후 벽에 닿지 않으면 사라지기까지의 시간(초).
	constexpr float ProjectileLifeSeconds = 3.0f;

	// 엔진 기본 구 메시(/Engine/BasicShapes/Sphere)의 반지름(cm). 반지름을 이 값으로 나눠 메시 배율을 정한다.
	constexpr float EngineSphereMeshRadius = 50.0f;
}

// 충돌 없는 구 메시 하나를 만들고 수명을 정한다. 월드 장애물과 군체 피격은 Advance()에서 조회한다.
ASwarmProjectile::ASwarmProjectile()
{
	PrimaryActorTick.bCanEverTick = true;
	InitialLifeSpan = ProjectileLifeSeconds;

	Mesh = CreateDefaultSubobject<UStaticMeshComponent>(TEXT("Mesh"));
	Mesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Mesh->SetGenerateOverlapEvents(false);
	Mesh->SetCastShadow(false);
	SetRootComponent(Mesh);

	static ConstructorHelpers::FObjectFinder<UStaticMesh> Sphere(TEXT("/Engine/BasicShapes/Sphere.Sphere"));

	if (Sphere.Succeeded())
	{
		Mesh->SetStaticMesh(Sphere.Object);
	}
}

// 생성 직후 Direction과 Speed(cm/s)로 월드 속도를 설정한다. InRadius(cm)는 겉모습과 피격 조회에 함께 사용한다.
// InTargetBoss는 약한 참조로 보관하며, 비어 있거나 이후 소멸해도 비행과 장애물 조회는 동작한다.
void ASwarmProjectile::Launch(const FVector& Direction, float Speed, float InRadius, ASwarmBossManager* InTargetBoss)
{
	Velocity = Direction.GetSafeNormal() * FMath::Max(0.0f, Speed);
	Radius = FMath::Max(0.0f, InRadius);
	TargetBoss = InTargetBoss;
	Mesh->SetRelativeScale3D(FVector(Radius / EngineSphereMeshRadius));
}

void ASwarmProjectile::Tick(float DeltaTime)
{
	Super::Tick(DeltaTime);

	Advance(DeltaTime);
}

// DeltaTime초 동안의 월드 이동 경로에서 첫 장애물을 구 Sweep으로 찾는다. 장애물이 있으면 접촉 순간의 탄 중심까지만
// 보스 격자를 조회하며, 조회를 마친 뒤 맞은 ID들을 제거한다. 장애물에 닿아 투사체를 파괴했으면 true를 반환한다.
// 구체를 제거한 틱의 장애물 조회부터 제거까지 걸린 시간을 현재 피해 구간에 누적한다.
bool ASwarmProjectile::Advance(float DeltaTime)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(Swarm_ProjectileAdvance);
	UWorld* World = GetWorld();

	if (!World || IsActorBeingDestroyed() || DeltaTime <= 0.0f || Velocity.IsNearlyZero())
	{
		return false;
	}

	const uint64 HitProcessingStart = FPlatformTime::Cycles64();
	const FVector Start = GetActorLocation();
	const FVector End = Start + Velocity * DeltaTime;

	FCollisionObjectQueryParams ObjectQuery;
	ObjectQuery.AddObjectTypesToQuery(ECC_WorldStatic);
	ObjectQuery.AddObjectTypesToQuery(ECC_WorldDynamic);

	FCollisionQueryParams QueryParams(SCENE_QUERY_STAT(SwarmProjectileSweep), false, this);

	if (AActor* OwnerActor = GetOwner())
	{
		QueryParams.AddIgnoredActor(OwnerActor);
	}

	if (APawn* InstigatorPawn = GetInstigator())
	{
		QueryParams.AddIgnoredActor(InstigatorPawn);
	}

	FHitResult WallHit;
	const bool bHitWall = World->SweepSingleByObjectType(WallHit, Start, End, FQuat::Identity, ObjectQuery,
		FCollisionShape::MakeSphere(Radius), QueryParams);
	const FVector TravelEnd = bHitWall ? FVector(WallHit.Location) : End;

	ASwarmBossManager* Boss = TargetBoss.Get();
	bool bHitSwarm = false;
	if (Boss)
	{
		const TArray<int32> HitParticleIds = Boss->FindHitParticleIds(Start, TravelEnd, Radius);
		bHitSwarm = !HitParticleIds.IsEmpty();
		if (bHitSwarm)
		{
			// 첫 명중 시 제거 전에 열어 이번 통과에서 발생한 손실을 한 번의 재분배로 묶는다.
			if (!bDamageWindowOpen)
			{
				Boss->BeginDamageWindow();
				bDamageWindowOpen = true;
				RemovedBeforeDamageWindow = TotalRemovedCount;
			}

			const int32 RemovedCount = Boss->RemoveHitParticles(HitParticleIds);
			TotalRemovedCount += RemovedCount;

			if (RemovedCount > 0)
			{
				const uint64 HitCycles = FPlatformTime::Cycles64() - HitProcessingStart;
				++DamageWindowHitTicks;
				DamageWindowHitCycles += HitCycles;
				DamageWindowPeakHitCycles = FMath::Max(DamageWindowPeakHitCycles, HitCycles);
			}
		}
	}

	SetActorLocation(TravelEnd);
	if (bHitWall)
	{
		// Destroyed()·EndPlay()에서 아직 열린 피해 구간을 닫는다.
		Destroy();
		return true;
	}

	// 기존 보스 경계 안의 Gap이나 경계 밖으로 이동 중인 구체를 맞힌 틱에서는 피해 구간을 유지한다.
	if (bDamageWindowOpen && (!Boss || (!bHitSwarm && !Boss->GetSwarmBounds().ExpandBy(Radius).IsInside(TravelEnd))))
	{
		CloseDamageWindow();
	}

	return false;
}

// 이 투사체가 연 피해 구간을 한 번만 닫고, 해당 구간의 제거 수와 명중 틱들의 처리 시간을 출력한다.
// 보스가 이미 소멸했어도 누적한 계측값을 출력하고 다음 피해 구간을 위해 비운다.
void ASwarmProjectile::CloseDamageWindow()
{
	if (!bDamageWindowOpen)
	{
		return;
	}

	bDamageWindowOpen = false;
	if (ASwarmBossManager* Boss = TargetBoss.Get())
	{
		Boss->EndDamageWindow();
	}

	if (DamageWindowHitTicks > 0)
	{
		UE_LOG(LogSwarmBoss, Display,
			TEXT("[SwarmPerf] 관통 피격 | %d개 제거 | %d틱 | 합계 %.3f ms | 틱 최대 %.3f ms"),
			TotalRemovedCount - RemovedBeforeDamageWindow, DamageWindowHitTicks,
			FPlatformTime::ToMilliseconds64(DamageWindowHitCycles), FPlatformTime::ToMilliseconds64(DamageWindowPeakHitCycles));
	}

	DamageWindowHitTicks = 0;
	DamageWindowHitCycles = 0;
	DamageWindowPeakHitCycles = 0;
}

// 충돌이나 수명 만료로 투사체를 파괴하면, BeginPlay 전이어도 이 투사체의 피해 구간을 닫는다.
void ASwarmProjectile::Destroyed()
{
	CloseDamageWindow();
	Super::Destroyed();
}

// 레벨 언로드 등으로 투사체가 Play를 마칠 때 열린 피해 구간을 닫고 종료 사유를 부모에게 전달한다.
void ASwarmProjectile::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	CloseDamageWindow();
	Super::EndPlay(EndPlayReason);
}
