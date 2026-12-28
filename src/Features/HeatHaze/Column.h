#pragma once

#include <algorithm>
#include <limits>

/** @brief Shape and visibility of the hot air column above a fire, in game units. */
namespace HeatHazeColumn
{
	inline constexpr float kMaxFireRadius = 128.0f;
	inline constexpr float kNearFadeStart = 48.0f;
	inline constexpr float kNearFadeRange = 96.0f;
	inline constexpr float kSlotFade = 256.0f;
	inline constexpr float kDistanceFadeShare = 0.25f;
	inline constexpr float kSizeFadeShare = 0.5f;
	inline constexpr float kMinCellPixels = 1.5f;
	inline constexpr float kFullCellPixels = 4.0f;

	/** @brief Vertical extent relative to the fire's center and widest horizontal reach. */
	struct Shape
	{
		float bottom;
		float top;
		float baseWidth;
		float topWidth;
	};

	/** @brief Fits a column to a fire: it starts inside the flame and widens as it rises. */
	[[nodiscard]] constexpr Shape GetShape(float a_fireRadius, float a_heightScale)
	{
		const float radius = std::clamp(a_fireRadius, 0.0f, kMaxFireRadius);
		return { -0.5f * radius, radius * (1.0f + a_heightScale), 0.8f * radius, radius * (0.8f + 0.25f * a_heightScale) };
	}

	/** @brief Linear fade from 0 at a_start to 1 at a_start + a_range. */
	[[nodiscard]] constexpr float Fade(float a_value, float a_start, float a_range)
	{
		return a_range > 0.0f ? std::clamp((a_value - a_start) / a_range, 0.0f, 1.0f) : (a_value >= a_start ? 1.0f : 0.0f);
	}

	/** @brief Fades fires that are too small, too close to the camera or near the distance limit. */
	[[nodiscard]] constexpr float GetWeight(float a_fireRadius, float a_minRadius, float a_distance, float a_maxDistance)
	{
		return Fade(a_fireRadius, a_minRadius, a_minRadius * kSizeFadeShare) *
		       Fade(a_distance, kNearFadeStart, kNearFadeRange) *
		       Fade(a_maxDistance - a_distance, 0.0f, a_maxDistance * kDistanceFadeShare);
	}

	/** @brief Fades the farthest drawn fires before a nearer one takes their slot. */
	[[nodiscard]] constexpr float GetSlotWeight(float a_distance, float a_firstDroppedDistance = std::numeric_limits<float>::max())
	{
		return Fade(a_firstDroppedDistance - a_distance, 0.0f, kSlotFade);
	}

	/** @brief Fades ripples that cover too few pixels to be more than flicker. */
	[[nodiscard]] constexpr float GetDetailWeight(float a_cellPixels)
	{
		return Fade(a_cellPixels, kMinCellPixels, kFullCellPixels - kMinCellPixels);
	}
}
