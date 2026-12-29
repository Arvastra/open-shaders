#include "HeatHaze.h"

#include "Deferred.h"
#include "GpuPass.h"
#include "HeatHaze/Column.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/MathUtils.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	HeatHaze::Settings,
	Enabled,
	Strength,
	Speed,
	Height,
	Distance,
	MinFireSize)

namespace
{
	constexpr float kScanInterval = 0.25f;
	constexpr uint32_t kMaxClassificationsPerScan = 256;
	constexpr uint32_t kGraceScans = 3;
	constexpr float kClusterDistance = 96.0f;
	constexpr float kMaxReferenceOffset = 2048.0f;
	constexpr float kFadeSeconds = 1.0f;
	constexpr float kSmoothingSeconds = 0.5f;
	constexpr float kMaxDeltaTime = 0.1f;

	constexpr float kRippleSize = 10.0f;      // Must match RippleSize in HeatHazeCS.hlsl
	constexpr float kRiseSpeed = 40.0f;       // Units per second at Speed 1
	constexpr float kPhaseWrap = 4096.0f;     // Ripples; keeps the noise coordinate precise
	constexpr float kOffsetUnits = 1.5f;      // Image shift at Strength 1, in units at the fire
	constexpr float kMaxOffsetShare = 0.01f;  // Of the target height
	constexpr uint32_t kThreadGroupSize = 8;  // Must match numthreads in HeatHazeCS.hlsl
	constexpr uint32_t kSeedRange = 1024;

	void SanitizeSettings(HeatHaze::Settings& a_settings)
	{
		const HeatHaze::Settings defaults;
		a_settings.Strength = Util::ClampFinite(a_settings.Strength, 0.0f, HeatHaze::kMaxStrength, defaults.Strength);
		a_settings.Speed = Util::ClampFinite(a_settings.Speed, 0.0f, HeatHaze::kMaxSpeed, defaults.Speed);
		a_settings.Height = Util::ClampFinite(a_settings.Height, HeatHaze::kMinHeight, HeatHaze::kMaxHeight, defaults.Height);
		a_settings.Distance = Util::ClampFinite(a_settings.Distance, HeatHaze::kMinDistance, HeatHaze::kMaxDistance, defaults.Distance);
		a_settings.MinFireSize = Util::ClampFinite(a_settings.MinFireSize, HeatHaze::kMinFireSize, HeatHaze::kMaxFireSize, defaults.MinFireSize);
	}
}

#define I18N_KEY_PREFIX "feature.heat_haze."

void HeatHaze::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	Util::AddTooltip(T(TKEY("enabled_tooltip"), "Makes the air above campfires, braziers and hearths shimmer. Takes effect at once."));

	ImGui::SliderFloat(T(TKEY("strength"), "Strength"), &settings.Strength, 0.0f, kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	Util::AddTooltip(T(TKEY("strength_tooltip"), "How far the hot air bends the image behind it."));

	ImGui::SliderFloat(T(TKEY("speed"), "Speed"), &settings.Speed, 0.0f, kMaxSpeed, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	Util::AddTooltip(T(TKEY("speed_tooltip"), "How fast the ripples rise."));

	ImGui::SliderFloat(T(TKEY("height"), "Height"), &settings.Height, kMinHeight, kMaxHeight, "%.1f", ImGuiSliderFlags_AlwaysClamp);
	Util::AddTooltip(T(TKEY("height_tooltip"), "How far the haze reaches above the flames, as a multiple of the size of the fire."));

	ImGui::SliderFloat(T(TKEY("distance"), "Distance"), &settings.Distance, kMinDistance, kMaxDistance, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	Util::AddTooltip(T(TKEY("distance_tooltip"), "Fires farther away than this have no haze. 70 units are about one meter."));

	ImGui::SliderFloat(T(TKEY("min_fire_size"), "Smallest Fire"), &settings.MinFireSize, kMinFireSize, kMaxFireSize, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	Util::AddTooltip(T(TKEY("min_fire_size_tooltip"), "Radius of the smallest flame that gets haze, in units. Lower it to include candles and torches on walls."));
}

#undef I18N_KEY_PREFIX

void HeatHaze::LoadSettings(json& o_json)
{
	settings = o_json;
	SanitizeSettings(settings);
}

void HeatHaze::SaveSettings(json& o_json)
{
	o_json = settings;
}

void HeatHaze::RestoreDefaultSettings()
{
	settings = {};
}

void HeatHaze::SetupResources()
{
	constantBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ConstantData>(), "HeatHaze::Constants");
	CompileShader();
}

void HeatHaze::ClearShaderCache()
{
	resourcesFailed = false;
	loggedStatuses = 0;
	hazeOutput.reset();
	CompileShader();
}

void HeatHaze::CompileShader()
{
	hazeCS = nullptr;
	hazeCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\HeatHaze\\HeatHazeCS.hlsl", {}, "cs_5_0")));
	if (!hazeCS)
		logger::error("[Heat Haze] Shader failed to compile, haze disabled until shaders are reloaded");
}

void HeatHaze::OnSceneTransitionReset(bool)
{
	loggedStatuses = 0;
	ClearFires();
	fireBaseCache.clear();
}

void HeatHaze::OnRuntimeDisabled()
{
	ClearFires();
	fireBaseCache.clear();
	hazeOutput.reset();
	loggedStatuses = 0;
	logger::info("[Heat Haze] Switched off");
}

json HeatHaze::GetDiagnostics()
{
	return {
		{ "Status", magic_enum::enum_name(status) },
		{ "ResourcesFailed", resourcesFailed },
		{ "TrackedFires", fires.size() },
		{ "Columns", constants.columnCount },
		{ "StrongestShiftPixels", strongestShift }
	};
}

void HeatHaze::SetStatus(Status a_status)
{
	status = a_status;
	const uint32_t bit = 1u << static_cast<uint32_t>(a_status);
	const bool fading = std::ranges::any_of(fires, [](const TrackedFire& a_fire) { return a_fire.strength < 1.0f; });
	if ((loggedStatuses & bit) || fading)
		return;
	loggedStatuses |= bit;
	logger::info("[Heat Haze] {}: {} fires tracked, {} columns, peak shift before noise and depth {:.2f} px", magic_enum::enum_name(a_status), fires.size(), constants.columnCount, strongestShift);
}

void HeatHaze::ClearFires()
{
	fires.clear();
	status = Status::kIdle;
	scanTimer = kScanInterval;
	preparedFrame = UINT32_MAX;
}

void HeatHaze::ScanFires()
{
	ZoneScopedN("HeatHaze::ScanFires");
	for (auto& fire : fires)
		++fire.missedScans;

	auto* tes = globals::game::tes;
	auto* player = globals::game::player;
	if (!tes || !player)
		return;

	uint32_t classified = 0;
	tes->ForEachReferenceInRange(player, settings.Distance, [&](RE::TESObjectREFR* a_ref) {
		constexpr auto next = RE::BSContainer::ForEachResult::kContinue;
		if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted())
			return next;
		auto* base = a_ref->GetBaseObject();
		if (!Util::IsPlacedFireCandidate(base))
			return next;
		const auto cached = fireBaseCache.find(base->GetFormID());
		const bool known = cached != fireBaseCache.end();
		if (known ? !cached->second : classified >= kMaxClassificationsPerScan)
			return next;
		auto* root = a_ref->Get3D();
		if (!root)
			return next;

		bool hasFire = false;
		fireSamples.clear();
		Util::CollectFireGeometry(root, false, hasFire, fireSamples);
		if (!known) {
			fireBaseCache.emplace(base->GetFormID(), hasFire);
			++classified;
		}

		fireClusters.clear();
		for (const auto& sample : fireSamples) {
			if (sample.center.GetSquaredDistance(a_ref->GetPosition()) > kMaxReferenceOffset * kMaxReferenceOffset)
				continue;
			const auto cluster = std::ranges::find_if(fireClusters, [&](const RE::NiBound& a_cluster) {
				return a_cluster.center.GetSquaredDistance(sample.center) <= kClusterDistance * kClusterDistance;
			});
			if (cluster == fireClusters.end())
				fireClusters.push_back(sample);
			else
				*cluster = Util::MergeBounds(*cluster, sample);
		}

		for (uint32_t index = 0; index < fireClusters.size(); ++index) {
			const auto& bound = fireClusters[index];
			const auto fire = std::ranges::find_if(fires, [&](const TrackedFire& a_fire) {
				return a_fire.refID == a_ref->GetFormID() && a_fire.cluster == index;
			});
			if (fire == fires.end()) {
				fires.push_back({ a_ref->GetFormID(), index, bound.center, bound.radius, bound.center, bound.radius, 0.0f, 0 });
				continue;
			}
			fire->sampleCenter = bound.center;
			fire->sampleRadius = bound.radius;
			fire->missedScans = 0;
		}
		return next;
	});
}

void HeatHaze::UpdateFires(float a_deltaTime)
{
	scanTimer += a_deltaTime;
	if (scanTimer >= kScanInterval) {
		scanTimer = 0.0f;
		ScanFires();
	}

	const float blend = 1.0f - std::exp(-a_deltaTime / kSmoothingSeconds);
	const float fadeStep = a_deltaTime / kFadeSeconds;
	for (auto& fire : fires) {
		fire.center += (fire.sampleCenter - fire.center) * blend;
		fire.radius += (fire.sampleRadius - fire.radius) * blend;
		fire.strength = std::clamp(fire.strength + (fire.missedScans < kGraceScans ? fadeStep : -fadeStep), 0.0f, 1.0f);
	}
	std::erase_if(fires, [](const TrackedFire& a_fire) { return a_fire.missedScans >= kGraceScans && a_fire.strength <= 0.0f; });
}

void HeatHaze::PlaceColumns()
{
	hazeRect = {};
	constants.columnCount = 0;
	strongestShift = 0.0f;

	// Later passes overwrite the cached camera with the first-person one, so the columns are placed now.
	const auto& camera = globals::game::frameBufferCached;
	const auto& view = camera.GetCameraView();
	const auto& projection = camera.GetCameraProjUnjittered();
	const auto& eye = camera.GetCameraPosAdjust();
	const float2 size = globals::state->screenSize;
	if (size.x < 1.0f || size.y < 1.0f || projection._11 <= 0.0f || projection._22 <= 0.0f)
		return;

	constants.viewRight = float3{ view._11, view._12, view._13 };
	constants.viewUp = float3{ view._21, view._22, view._23 };
	constants.viewForward = float3{ view._31, view._32, view._33 };
	constants.tanHalfFovX = 1.0f / projection._11;
	constants.tanHalfFovY = 1.0f / projection._22;
	constants.pixelsPerUnit = 0.5f * size.y * projection._22;

	struct Candidate
	{
		float distance;
		Column column;
		Util::ScreenRect rect;
	};
	std::vector<Candidate> candidates;
	candidates.reserve(fires.size());
	for (const auto& fire : fires) {
		const float3 center{ fire.center.x - eye.x, fire.center.y - eye.y, fire.center.z - eye.z };
		const float viewDepth = center.Dot(constants.viewForward);
		if (viewDepth <= HeatHazeColumn::kNearFadeStart)
			continue;
		const float distance = center.Length();
		const float weight = fire.strength *
		                     HeatHazeColumn::GetWeight(fire.radius, settings.MinFireSize, distance, settings.Distance) *
		                     HeatHazeColumn::GetDetailWeight(kRippleSize * constants.pixelsPerUnit / viewDepth);
		if (weight <= 0.0f)
			continue;

		const auto shape = HeatHazeColumn::GetShape(fire.radius, settings.Height);
		const float3 boxCenter{ fire.center.x, fire.center.y, fire.center.z + 0.5f * (shape.top + shape.bottom) };
		const float3 halfExtent{ shape.topWidth, shape.topWidth, 0.5f * (shape.top - shape.bottom) };
		const auto rect = Util::ProjectBoxToScreenRect(boxCenter, halfExtent, size);
		if (rect.Empty())
			continue;
		const float seed = static_cast<float>((fire.refID * 7u + fire.cluster * 31u) % kSeedRange);
		candidates.push_back({ distance, { center, viewDepth, shape.bottom, shape.top, shape.baseWidth, shape.topWidth, weight, seed, {} }, rect });
	}

	std::ranges::sort(candidates, {}, &Candidate::distance);
	const float firstDropped = candidates.size() > kMaxColumns ? candidates[kMaxColumns].distance : std::numeric_limits<float>::max();
	for (auto& candidate : candidates | std::views::take(kMaxColumns)) {
		candidate.column.weight *= HeatHazeColumn::GetSlotWeight(candidate.distance, firstDropped);
		if (candidate.column.weight <= 0.0f)
			continue;
		constants.columns[constants.columnCount++] = candidate.column;
		strongestShift = std::max(strongestShift, candidate.column.weight * kOffsetUnits * settings.Strength * constants.pixelsPerUnit / candidate.column.viewDepth);
		hazeRect.Include(candidate.rect);
	}
	if (constants.columnCount)
		preparedFrame = globals::state->frameCount;
	else
		SetStatus(fires.empty() ? Status::kNoFires : Status::kNoColumns);
}

void HeatHaze::Prepass()
{
	if (!settings.Enabled)
		hazeOutput.reset();
	if (!settings.Enabled || settings.Strength <= 0.0f || !hazeCS || resourcesFailed || globals::state->IsFullScreenMenuOpen()) {
		if (!fires.empty())
			ClearFires();
		return;
	}

	const float deltaTime = std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, kMaxDeltaTime);
	constants.phase = std::fmod(constants.phase + deltaTime * settings.Speed * kRiseSpeed / kRippleSize, kPhaseWrap);
	UpdateFires(deltaTime);
	PlaceColumns();
}

bool HeatHaze::EnsureOutput(ID3D11Texture2D* a_source)
{
	D3D11_TEXTURE2D_DESC desc{};
	a_source->GetDesc(&desc);
	if (desc.SampleDesc.Count != 1)
		return false;
	if (hazeOutput && hazeOutput->desc.Width == desc.Width && hazeOutput->desc.Height == desc.Height && hazeOutput->desc.Format == desc.Format)
		return true;

	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	desc.CPUAccessFlags = 0;
	desc.MiscFlags = 0;
	auto next = std::make_unique<Texture2D>(desc, "HeatHaze::Output");
	next->CreateUAV({ .Format = desc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = 0 } });
	hazeOutput = std::move(next);
	return true;
}

void HeatHaze::OnBeforePostProcessing(RE::RENDER_TARGET a_renderTarget)
{
	auto* state = globals::state;
	if (!settings.Enabled || preparedFrame != state->frameCount || !state->inScenePostProcessing || resourcesFailed || !hazeCS || !constantBuffer)
		return;
	preparedFrame = UINT32_MAX;

	// The columns are placed at full size, which the scene and its depth only have after upscaling.
	const float2 fullSize = state->screenSize;
	const float2 renderSize = Util::ConvertToDynamic(fullSize);
	const auto index = static_cast<int>(a_renderTarget);
	if (renderSize.x != fullSize.x || renderSize.y != fullSize.y || index < 0 || index >= Util::GetRenderTargetCount()) {
		SetStatus(Status::kNotFullSize);
		return;
	}

	auto* renderer = globals::game::renderer;
	auto& target = renderer->GetRuntimeData().renderTargets[index];
	auto* targetTexture = Util::AsReal(target.texture);
	auto* targetSRV = Util::AsReal(target.SRV);
	auto* depthSRV = Util::AsReal(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].depthSRV);
	auto* sampler = globals::deferred ? globals::deferred->linearSampler : nullptr;
	D3D11_TEXTURE2D_DESC depthDesc{};
	if (!targetTexture || !targetSRV || !sampler || !Util::GetTexture2DDesc(depthSRV, depthDesc)) {
		SetStatus(Status::kMissingInput);
		return;
	}

	CS_GPU_PASS("HeatHaze::Distort");
	auto* context = globals::d3d::context;
	try {
		if (!EnsureOutput(targetTexture)) {
			SetStatus(Status::kUnsupportedTarget);
			return;
		}

		const uint32_t width = hazeOutput->desc.Width;
		const uint32_t height = hazeOutput->desc.Height;
		constants.targetSize = float2{ static_cast<float>(width), static_cast<float>(height) };
		const float2 scale{ constants.targetSize.x / fullSize.x, constants.targetSize.y / fullSize.y };
		const auto scaleEdge = [](uint32_t a_edge, float a_scale, uint32_t a_limit) {
			return std::min(a_limit, static_cast<uint32_t>(std::ceil(static_cast<float>(a_edge) * a_scale)));
		};
		constants.rectMin[0] = scaleEdge(hazeRect.left, scale.x, width);
		constants.rectMin[1] = scaleEdge(hazeRect.top, scale.y, height);
		constants.rectMax[0] = scaleEdge(hazeRect.right, scale.x, width);
		constants.rectMax[1] = scaleEdge(hazeRect.bottom, scale.y, height);
		if (constants.rectMin[0] >= constants.rectMax[0] || constants.rectMin[1] >= constants.rectMax[1]) {
			SetStatus(Status::kOffScreen);
			return;
		}
		constants.depthSize = float2{ static_cast<float>(depthDesc.Width), static_cast<float>(depthDesc.Height) };
		constants.pixelsPerUnit *= scale.y;
		constants.worldOffset = kOffsetUnits * settings.Strength;
		constants.maxPixelOffset = kMaxOffsetShare * constants.targetSize.y;
		constantBuffer->Update(constants);
	} catch (const std::exception& error) {
		logger::error("[Heat Haze] Disabled until shaders are reloaded: {}", error.what());
		resourcesFailed = true;
		return;
	}

	context->OMSetRenderTargets(0, nullptr, nullptr);
	globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);

	ID3D11Buffer* buffer = constantBuffer->CB();
	ID3D11ShaderResourceView* srvs[]{ targetSRV, depthSRV };
	ID3D11UnorderedAccessView* uav = hazeOutput->uav.get();
	context->CSSetShader(hazeCS.get(), nullptr, 0);
	state->BindSharedDataCS(context);
	context->CSSetConstantBuffers(0, 1, &buffer);
	context->CSSetSamplers(0, 1, &sampler);
	context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);

	const auto groups = [](uint32_t a_pixels) { return (a_pixels + kThreadGroupSize - 1) / kThreadGroupSize; };
	context->Dispatch(groups(constants.rectMax[0] - constants.rectMin[0]), groups(constants.rectMax[1] - constants.rectMin[1]), 1);

	ID3D11Buffer* nullBuffer = nullptr;
	ID3D11ShaderResourceView* nullSRVs[ARRAYSIZE(srvs)]{};
	ID3D11UnorderedAccessView* nullUAV = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
	context->CSSetShaderResources(0, ARRAYSIZE(nullSRVs), nullSRVs);
	context->CSSetConstantBuffers(0, 1, &nullBuffer);
	context->CSSetShader(nullptr, nullptr, 0);

	const D3D11_BOX region{ constants.rectMin[0], constants.rectMin[1], 0, constants.rectMax[0], constants.rectMax[1], 1 };
	context->CopySubresourceRegion(targetTexture, 0, region.left, region.top, 0, hazeOutput->resource.get(), 0, &region);
	SetStatus(Status::kDrawn);
}
