#include "Features/HeatHaze/Column.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using namespace HeatHazeColumn;

TEST_CASE("Heat haze column starts in the flame and widens above it", "[heathaze]")
{
	const auto shape = GetShape(40.0f, 2.5f);
	REQUIRE(shape.bottom < 0.0f);
	REQUIRE(shape.top == Catch::Approx(140.0f));
	REQUIRE(shape.topWidth > shape.baseWidth);
	REQUIRE(GetShape(40.0f, 4.0f).top > shape.top);
}

TEST_CASE("Heat haze column size is bounded for oversized fire bounds", "[heathaze]")
{
	const auto limit = GetShape(kMaxFireRadius, 2.5f);
	const auto oversized = GetShape(kMaxFireRadius * 10.0f, 2.5f);
	REQUIRE(oversized.top == limit.top);
	REQUIRE(oversized.topWidth == limit.topWidth);
}

TEST_CASE("Heat haze fades at the camera, the distance limit and the size limit", "[heathaze]")
{
	constexpr float kMinRadius = 12.0f;
	constexpr float kLimit = 3072.0f;
	REQUIRE(GetWeight(40.0f, kMinRadius, 1000.0f, kLimit) == 1.0f);
	REQUIRE(GetWeight(kMinRadius, kMinRadius, 1000.0f, kLimit) == 0.0f);
	REQUIRE(GetWeight(40.0f, kMinRadius, kNearFadeStart, kLimit) == 0.0f);
	REQUIRE(GetWeight(40.0f, kMinRadius, kLimit, kLimit) == 0.0f);
	const float nearLimit = GetWeight(40.0f, kMinRadius, kLimit * 0.9f, kLimit);
	REQUIRE(nearLimit > 0.0f);
	REQUIRE(nearLimit < 1.0f);
}

TEST_CASE("Heat haze fades a column before it loses its slot", "[heathaze]")
{
	REQUIRE(GetSlotWeight(500.0f) == 1.0f);
	REQUIRE(GetSlotWeight(500.0f, 500.0f) == 0.0f);
	REQUIRE(GetSlotWeight(500.0f, 500.0f + kSlotFade) == 1.0f);
	REQUIRE(GetSlotWeight(500.0f, 500.0f + 0.5f * kSlotFade) == Catch::Approx(0.5f));
}

TEST_CASE("Heat haze drops ripples smaller than a few pixels", "[heathaze]")
{
	REQUIRE(GetDetailWeight(kMinCellPixels) == 0.0f);
	REQUIRE(GetDetailWeight(kFullCellPixels) == 1.0f);
}
