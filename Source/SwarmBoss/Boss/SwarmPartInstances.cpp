#include "SwarmPartInstances.h"

// 보류 상태를 바꾸고 직전 구간에서 물리 갱신을 건너뛴 컴포넌트 Transform 콜백 수를 반환한다.
int32 USwarmPartInstances::SetDeferBodyTransforms(bool bDefer)
{
	bDeferBodyTransforms = bDefer;
	const int32 PreviousUpdates = DeferredComponentUpdates;
	DeferredComponentUpdates = 0;
	return PreviousUpdates;
}

// 보류 중에는 이 부위의 위치·렌더 상태를 갱신하되 인스턴스 충돌 바디는 이후 최종 좌표 적용까지 유지한다.
// 부모가 전달한 플래그와 별도로 각 부위가 자기 보류 상태를 확인한다.
void USwarmPartInstances::OnUpdateTransform(EUpdateTransformFlags UpdateTransformFlags, ETeleportType Teleport)
{
	if (bDeferBodyTransforms)
	{
		UpdateTransformFlags = UpdateTransformFlags | EUpdateTransformFlags::SkipPhysicsUpdate;
		++DeferredComponentUpdates;
	}

	Super::OnUpdateTransform(UpdateTransformFlags, Teleport);
}
