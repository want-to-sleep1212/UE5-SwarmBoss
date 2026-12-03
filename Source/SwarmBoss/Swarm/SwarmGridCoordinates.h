#pragma once

#include "CoreMinimal.h"

namespace SwarmGrid
{
	// 격자와 같은 기준 공간의 Position을 한 변이 CellSize인 셀의 정수 좌표로 바꾼다.
	// CellSize는 양수이며, 음수 위치도 각 축을 내림해 셀을 정한다.
	inline FIntVector ToCell(const FVector& Position, double CellSize)
	{
		return FIntVector(
			FMath::FloorToInt32(Position.X / CellSize),
			FMath::FloorToInt32(Position.Y / CellSize),
			FMath::FloorToInt32(Position.Z / CellSize));
	}
}
