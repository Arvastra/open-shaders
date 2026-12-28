#include "Common/SharedData.hlsli"
#include "Common/ValueNoise.hlsli"

static const uint MaxColumns = 16;
static const float RippleSize = 10.0;
static const float RippleStretch = 0.5;
static const float ChurnSpeed = 0.35;
static const float DetailScale = 2.3;
static const float DetailWeight = 0.4;
static const float DepthFade = 96.0;
static const float SeedSpacing = 17.0;
static const float MinPixelOffset = 0.05;

struct Column
{
	float3 Center;
	float ViewDepth;
	float Bottom;
	float Top;
	float BaseWidth;
	float TopWidth;
	float Weight;
	float Seed;
	float2 pad;
};

cbuffer HeatHazeCB : register(b0)
{
	float3 ViewRight;
	float TanHalfFovX;
	float3 ViewUp;
	float TanHalfFovY;
	float3 ViewForward;
	uint ColumnCount;
	uint2 RectMin;
	uint2 RectMax;
	float2 TargetSize;
	float2 DepthSize;
	float Phase;
	float WorldOffset;
	float MaxPixelOffset;
	float PixelsPerUnit;
	Column Columns[MaxColumns];
};

Texture2D<float4> SceneColor : register(t0);
Texture2D<float> SceneDepth : register(t1);
SamplerState LinearSampler : register(s0);
RWTexture2D<float4> Output : register(u0);

float GetViewDepth(float2 pixelPosition)
{
	const float2 depthPosition = min(pixelPosition / TargetSize * DepthSize, DepthSize - 1.0);
	return SharedData::GetScreenDepth(SceneDepth.Load(int3(depthPosition, 0)));
}

float2 GetRipple(float across, float up, float seed)
{
	const float3 position = float3(across / RippleSize, up * RippleStretch / RippleSize - Phase * RippleStretch, seed * SeedSpacing + Phase * ChurnSpeed);
	const float2 broad = ValueNoise::Evaluate3(position).xy - 0.5;
	const float2 fine = ValueNoise::Evaluate3(position * DetailScale).xy - 0.5;
	return 2.0 * lerp(broad, fine, DetailWeight);
}

[numthreads(8, 8, 1)] void main(uint2 dispatchID : SV_DispatchThreadID) {
	const uint2 pixel = RectMin + dispatchID;
	if (any(pixel >= RectMax))
		return;

	const float4 original = SceneColor[pixel];
	Output[pixel] = original;

	const float2 position = pixel + 0.5;
	const float2 ndc = float2(position.x / TargetSize.x * 2.0 - 1.0, 1.0 - position.y / TargetSize.y * 2.0);
	const float3 ray = ViewForward + ViewRight * (ndc.x * TanHalfFovX) + ViewUp * (ndc.y * TanHalfFovY);
	const float sceneDepth = GetViewDepth(position);

	float2 offset = 0.0;
	float farthestColumn = 0.0;
	[loop] for (uint i = 0; i < ColumnCount; ++i)
	{
		const Column column = Columns[i];
		// The column is sampled on the plane through the fire that faces the camera.
		const float3 local = ray * column.ViewDepth - column.Center;
		const float behind = saturate((sceneDepth - column.ViewDepth) / DepthFade);
		if (behind <= 0.0 || local.z <= column.Bottom || local.z >= column.Top)
			continue;

		const float rise = (local.z - column.Bottom) / (column.Top - column.Bottom);
		const float edge = saturate(1.0 - length(local.xy) / lerp(column.BaseWidth, column.TopWidth, rise));
		const float density = smoothstep(0.0, 0.5, edge) * smoothstep(0.0, 0.2, rise) * (1.0 - smoothstep(0.4, 1.0, rise));
		const float amount = density * behind * column.Weight;
		if (amount <= 0.0)
			continue;

		offset += GetRipple(dot(local, ViewRight), local.z, column.Seed) * (amount * WorldOffset * PixelsPerUnit / column.ViewDepth);
		farthestColumn = max(farthestColumn, column.ViewDepth);
	}

	const float offsetLength = length(offset);
	if (offsetLength < MinPixelOffset)
		return;
	offset *= min(1.0, MaxPixelOffset / offsetLength);

	const float2 source = clamp(position + offset, 0.5, TargetSize - 0.5);
	// Keeps objects in front of the fire from smearing into the haze.
	if (GetViewDepth(source) < farthestColumn)
		return;
	Output[pixel] = float4(SceneColor.SampleLevel(LinearSampler, source / TargetSize, 0).rgb, original.a);
}
