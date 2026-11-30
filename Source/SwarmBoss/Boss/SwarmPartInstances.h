#pragma once

#include "Components/InstancedStaticMeshComponent.h"
#include "SwarmPartInstances.generated.h"

// 재분배 동안 부위 컴포넌트 이동에서 발생하는 중간 물리 갱신을 보류한다.
UCLASS()
class USwarmPartInstances : public UInstancedStaticMeshComponent
{
	GENERATED_BODY()

public:
	// true로 설정하면 다음 부위 Transform 전파부터 기본 충돌 바디 갱신을 보류한다.
	int32 SetDeferBodyTransforms(bool bDefer);

protected:
	virtual void OnUpdateTransform(EUpdateTransformFlags UpdateTransformFlags, ETeleportType Teleport) override;

private:
	bool bDeferBodyTransforms = false;
	int32 DeferredComponentUpdates = 0;
};
