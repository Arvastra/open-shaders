#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "Utils/ScreenRect.h"

#include <winrt/base.h>

/** @brief Bends the image behind the hot air that rises from placed fires. */
struct HeatHaze : Feature
{
	static constexpr uint32_t kMaxColumns = 16;
	static constexpr float kMaxStrength = 3.0f;
	static constexpr float kMaxSpeed = 3.0f;
	static constexpr float kMinHeight = 0.5f;
	static constexpr float kMaxHeight = 6.0f;
	static constexpr float kMinDistance = 512.0f;
	static constexpr float kMaxDistance = 8192.0f;
	static constexpr float kMinFireSize = 2.0f;
	static constexpr float kMaxFireSize = 64.0f;

	/** @brief Persisted Heat Haze settings. */
	struct Settings
	{
		bool Enabled = false;
		float Strength = 1.0f;
		float Speed = 1.0f;
		float Height = 2.5f;
		float Distance = 3072.0f;
		float MinFireSize = 12.0f;
	} settings;

	/** @brief Returns the stable feature name. */
	virtual inline std::string GetName() override { return "Heat Haze"; }
	/** @brief Returns the localized feature name. */
	virtual std::string GetDisplayName() override { return T("feature.heat_haze.name", "Heat Haze"); }
	/** @brief Returns the shader configuration name. */
	virtual inline std::string GetShortName() override { return "HeatHaze"; }
	/** @brief Returns the menu category. */
	virtual std::string_view GetCategory() const override { return FeatureCategories::kPostProcessing; }
	/** @brief Returns the localized feature summary. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.heat_haze.description", "Makes the air above placed fires shimmer."),
			{ T("feature.heat_haze.key_feature_1", "Rising ripples bend what is seen behind campfires, braziers and hearths"),
				T("feature.heat_haze.key_feature_2", "Objects in front of a fire stay sharp") } };
	}

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void DrawSettings() override;

	/** @brief Creates the constant buffer and compiles the haze shader. */
	virtual void SetupResources() override;
	/** @brief Recompiles the haze shader and clears the failure latch. */
	virtual void ClearShaderCache() override;
	/** @brief Tracks nearby fires and places their columns with the world camera. */
	virtual void Prepass() override;
	/** @brief Bends the upscaled scene before tone mapping reads it. */
	virtual void OnBeforePostProcessing(RE::RENDER_TARGET a_renderTarget) override;
	/** @brief Forgets fires of the previous location. */
	virtual void OnSceneTransitionReset(bool a_opening) override;
	/** @brief Releases the output texture and tracked fires. */
	virtual void OnRuntimeDisabled() override;
	/** @brief Reports what the last frame did, and why nothing was drawn. */
	virtual json GetDiagnostics() override;

private:
	/** @brief Outcome of the last frame that had the haze enabled. */
	enum class Status : uint32_t
	{
		kIdle,
		kNoFires,
		kNoColumns,
		kNotFullSize,
		kMissingInput,
		kUnsupportedTarget,
		kOffScreen,
		kDrawn
	};

	/** @brief One column, matching Column in HeatHazeCS.hlsl. */
	struct Column
	{
		float3 center;  ///< Relative to the camera
		float viewDepth;
		float bottom;
		float top;
		float baseWidth;
		float topWidth;
		float weight;
		float seed;
		float pad[2];
	};
	STATIC_ASSERT_ALIGNAS_16(Column);

	/** @brief Pass constants, matching HeatHazeCB in HeatHazeCS.hlsl. */
	struct ConstantData
	{
		float3 viewRight;
		float tanHalfFovX;
		float3 viewUp;
		float tanHalfFovY;
		float3 viewForward;
		uint32_t columnCount;
		uint32_t rectMin[2];
		uint32_t rectMax[2];
		float2 targetSize;
		float2 depthSize;
		float phase;
		float worldOffset;
		float maxPixelOffset;
		float pixelsPerUnit;  ///< Target pixels one unit covers at a view depth of one unit
		Column columns[kMaxColumns];
	};
	STATIC_ASSERT_ALIGNAS_16(ConstantData);

	struct TrackedFire
	{
		RE::FormID refID;
		uint32_t cluster;
		RE::NiPoint3 sampleCenter;
		float sampleRadius;
		RE::NiPoint3 center;
		float radius;
		float strength;
		uint32_t missedScans;
	};

	void CompileShader();
	void ClearFires();
	void ScanFires();
	void UpdateFires(float a_deltaTime);
	void PlaceColumns();
	bool EnsureOutput(ID3D11Texture2D* a_source);
	void SetStatus(Status a_status);

	winrt::com_ptr<ID3D11ComputeShader> hazeCS;
	std::unique_ptr<ConstantBuffer> constantBuffer;
	std::unique_ptr<Texture2D> hazeOutput;
	bool resourcesFailed = false;
	Status status = Status::kIdle;
	uint32_t loggedStatuses = 0;
	float strongestShift = 0.0f;  ///< Largest image shift of the placed columns, in pixels

	std::vector<TrackedFire> fires;
	std::vector<RE::NiBound> fireSamples;
	std::vector<RE::NiBound> fireClusters;
	std::unordered_map<RE::FormID, bool> fireBaseCache;
	float scanTimer = 0.0f;

	ConstantData constants{};
	Util::ScreenRect hazeRect;
	uint32_t preparedFrame = UINT32_MAX;
};
