#pragma once

#include "CoreMinimal.h"

// 목표 배정 설정. 길이는 cm.
struct FSwarmAssignSettings
{
	// 구체와 목표를 각각 담는 격자의 칸 한 변 길이.
	double CellSize = 22.0;

	// 이 거리보다 멀리 가는 배정을 "먼 이동"으로 보고 도미노로 고친다. 고친 사슬 안의 이동은 모두 이 거리 이내다.
	double LongMoveThreshold = 44.0;

	// 한 번의 배정에서 도미노 고치기를 시도할 최대 수. 0이면 고치지 않는다(그리디 결과 그대로).
	int32 MaxLongMoveRepairs = 50;

	// 도미노에서 방향 조건별 BFS 한 번에 꺼내 볼 최대 구체 수.
	int32 MaxSearchNodes = 4096;
};

// Assign() 한 번에서 각 단계에 걸린 시간(ms).
struct FSwarmAssignTimings
{
	double GridMs = 0.0;
	double FindNearestMs = 0.0; // 목표별 최근접 탐색과 즉시 배정.
	double DominoMs = 0.0;
	double DominoSetupMs = 0.0;
	double DominoCollectMs = 0.0;
	double DominoSortAndStoreMs = 0.0;
	double DominoBFSMs = 0.0;
	double DominoApplyMs = 0.0;
};

// 방향 조건별 BFS 횟수, 실패 횟수, 꺼내 본 구체 수와 처음 만든 주변 목표 목록 수.
struct FSwarmDominoPassStats
{
	int32 Searches = 0;
	int32 Failures = 0;
	int64 Expanded = 0;
	int32 RangeQueries = 0;
};

// 배정 결과 통계. 거리는 cm.
struct FSwarmAssignStats
{
	double MaxMove = 0.0;
	double AverageMove = 0.0;

	// 최종 배정에서 LongMoveThreshold보다 멀리 가는 수.
	int32 LongMoves = 0;

	// 도미노 전(그리디 직후) 먼 이동 수와, 도미노로 고친 수.
	int32 GreedyLongMoves = 0;
	int32 Repaired = 0;

	// 내적 0.5, 내적 0, 방향 제한 없음 순서의 도미노 탐색 통계.
	FSwarmDominoPassStats DominoPasses[3];

	// 최근접 배정의 마지막 방문 겹별 목표 수. 0은 시작 칸, 3은 3겹 이상이다.
	int32 SearchRingCounts[4] = {};
	int32 MaxSearchRing = 0;
	// 격자 순회를 멈추고 남은 구체를 직접 검사한 목표 수. SearchRingCounts에도 포함한다.
	int32 DirectScans = 0;

	double Milliseconds = 0.0;
	FSwarmAssignTimings Timings;
};

/**
 * 구체 시작 위치와 같은 수의 목표 위치를 1:1로 짝짓는다. 엔진 상태와 무관한 순수 계산이다.
 * 목표 배열 순서대로 가장 가까운 미배정 구체를 즉시 고르므로, 먼저 배정한 목표가 이후에 고를 수 있는 구체에 영향을 준다.
 * 그런 먼 이동은 도미노(주변 구체가 한 칸씩 밀려 빈자리를 메우는 사슬)로 바꿔 기준 이내 이동으로 고친다.
 */
struct SWARMBOSS_API FSwarmTargetAssigner
{
	// Starts[i]에 배정한 목표 번호를 OutTargetIndices[i]에 담는다. 모든 목표는 정확히 한 번 쓰인다.
	// 같은 입력이면 항상 같은 결과를 낸다. 개수가 다르거나 설정이 잘못되면 빈 배열과 false를 반환한다.
	static bool Assign(TConstArrayView<FVector> Starts, TConstArrayView<FVector> Targets,
		const FSwarmAssignSettings& Settings, TArray<int32>& OutTargetIndices, FSwarmAssignStats* OutStats = nullptr);
};
