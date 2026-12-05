#include "vepch.h"
#include "WaterMaterial.h"

#include "Core/Application.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>

namespace ve {

	namespace {

		constexpr const char* kWaterShaderPath = "VostaEngine/resources/shaders/water.glsl";
		constexpr const char* kWaterShaderName = "water";   // ShaderLibrary key: the file stem
		constexpr float kPi = 3.14159265358979323846f;
		constexpr float kGravity = 9.81f;
		constexpr float kGoldenAngle = 2.39996323f;   // 137.5 degrees, in radians
		// Golden-ratio wavelength falloff. Neighbouring wavelengths sit a factor of
		// 1/phi apart; phi is irrational, so the set has no common period and the
		// waves never re-align into a visible tile -- unlike a rational ladder (e.g.
		// 0.7), whose near-commensurate spacing beats into an obvious grid.
		constexpr float kGoldenRatio = 1.6180339887f;

		// Detail-normal layer tuning. Strength is in normal-slope units, tiling in
		// tiles per metre, scroll in tiles per second, fade range in metres.
		// Isolation test: 0 disables the detail-normal perturbation entirely.
		constexpr float kDetailStrength = 0.0f;
		constexpr float kDetailTiling   = 0.35f;
		const glm::vec2 kDetailScroll0{  0.060f, 0.030f };
		const glm::vec2 kDetailScroll1{ -0.045f, 0.050f };
		const glm::vec2 kDetailFade{ 25.0f, 120.0f };

		// A tileable tangent-space normal map built from a handful of periodic
		// waves. Integer frequencies make it wrap seamlessly; amplitude falls with
		// frequency so the relief reads as a ripple, not noise. Two maps drawn with
		// different seeds stop their overlap from lining up.
		Ref<Texture2D> makeRippleNormalMap(uint32_t size, uint32_t seed) {
			std::mt19937 rng(seed);
			auto rnd = [&rng](float lo, float hi) {
				return lo + (hi - lo) * (float)(rng() & 0xFFFFFFu) / (float)0xFFFFFFu;
			};

			struct Wave { float nx, ny, amp, phase; };
			std::vector<Wave> waves;
			waves.reserve(6);
			while (waves.size() < 6) {
				const float nx = std::round(rnd(-7.0f, 7.0f));
				const float ny = std::round(rnd(-7.0f, 7.0f));
				const float len = std::sqrt(nx * nx + ny * ny);
				if (len < 0.5f) continue;
				waves.push_back({ nx, ny, 1.0f / (len * len), rnd(0.0f, 6.2831853f) });
			}

			std::vector<uint8_t> px((size_t)size * (size_t)size * 4u);
			const float twoPi  = 6.2831853f;
			const float relief = 0.06f;
			for (uint32_t y = 0; y < size; ++y) {
				for (uint32_t x = 0; x < size; ++x) {
					const float u = (float)x / (float)size;
					const float v = (float)y / (float)size;
					// Analytic gradient of h(u,v) = sum amp*sin(2pi(nx*u + ny*v)+phase).
					float dhdu = 0.0f, dhdv = 0.0f;
					for (const Wave& w : waves) {
						const float c = std::cos(twoPi * (w.nx * u + w.ny * v) + w.phase);
						dhdu += w.amp * twoPi * w.nx * c;
						dhdv += w.amp * twoPi * w.ny * c;
					}
					const glm::vec3 n = glm::normalize(glm::vec3(-dhdu * relief, -dhdv * relief, 1.0f));
					const size_t o = ((size_t)y * (size_t)size + (size_t)x) * 4u;
					px[o + 0] = (uint8_t)std::lround((n.x * 0.5f + 0.5f) * 255.0f);
					px[o + 1] = (uint8_t)std::lround((n.y * 0.5f + 0.5f) * 255.0f);
					px[o + 2] = (uint8_t)std::lround((n.z * 0.5f + 0.5f) * 255.0f);
					px[o + 3] = 255;
				}
			}

			SamplerDesc samp;
			samp.minFilter = TextureFilter::LINEAR_MIPMAP_LINEAR;
			samp.magFilter = TextureFilter::LINEAR;
			samp.wrapS = TextureWrap::Repeat;
			samp.wrapT = TextureWrap::Repeat;
			samp.mipmaps = true;

			Ref<Texture2D> tex = Texture2D::create(size, size, TextureFormat::RGBA, samp);
			if (tex) {
				tex->setData(px.data(), (uint32_t)px.size());
				tex->genMipmaps();
			}
			return tex;
		}

		const Ref<Texture2D>& rippleNormal0() {
			static const Ref<Texture2D> tex = makeRippleNormalMap(256, 0x51ed2701u);
			return tex;
		}

		const Ref<Texture2D>& rippleNormal1() {
			static const Ref<Texture2D> tex = makeRippleNormalMap(256, 0x1b873593u);
			return tex;
		}

	} // namespace

	std::vector<WaterWave> buildWaterWaves(float waveLength, float amplitude,
	                                       float steepness, int count,
	                                       float windDirectionDeg, float windSpeed) {
		std::vector<WaterWave> waves;

		const int n = std::clamp(count, 0, kWaterWaveSlots);
		if (n <= 0 || waveLength <= 0.0f || amplitude <= 0.0f)
			return waves;

		const float lambda0 = waveLength;
		const float steep = std::clamp(steepness, 0.0f, 1.0f);
		const float base = glm::radians(windDirectionDeg);

		waves.reserve(static_cast<size_t>(n));
		for (int i = 0; i < n; ++i) {
			WaterWave w{};

			const float lambda = lambda0 * std::pow(1.0f / kGoldenRatio, static_cast<float>(i));
			w.k = 2.0f * kPi / lambda;
			w.amplitude = amplitude * (lambda / lambda0);

			// Golden-angle spacing keeps the directions from pairing up, which is
			// what produces the grid-like interference of a hand-picked set.
			const float phi = base + kGoldenAngle * static_cast<float>(i);
			w.dir = glm::vec2(std::cos(phi), std::sin(phi));

			// Deep-water dispersion: long waves travel faster, which is what makes
			// the pattern change shape instead of translating as a whole.
			w.omega = std::sqrt(kGravity * w.k) * std::max(windSpeed, 0.0f);

			// Deterministic per-slot phase: the same parameters always give the same
			// pattern, so a reload does not reshuffle the surface.
			const float hashed = std::sin(static_cast<float>(i) * 12.9898f) * 43758.5453f;
			w.phase = (hashed - std::floor(hashed)) * 2.0f * kPi;

			if (steep > 0.0f && w.k > 0.0f && w.amplitude > 0.0f)
				w.q = steep / (static_cast<float>(n) * w.k * w.amplitude);

			waves.push_back(w);
		}
		return waves;
	}

	void WaterMaterial::setWaves(std::vector<WaterWave> waves) {
		m_waves = std::move(waves);
	}

	void WaterMaterial::setSurface(const glm::vec2& size,
	                               const glm::vec3& shallowColor, const glm::vec3& deepColor,
	                               float clarity, float depthFade, float baseOpacity) {
		m_size = size;
		m_shallowColor = shallowColor;
		m_deepColor = deepColor;
		m_clarity = clarity;
		m_depthFade = depthFade;
		m_baseOpacity = baseOpacity;
	}

	Ref<Shader> WaterMaterial::getShader() {
		// The library owns the shader, so it is released before the GL context goes
		// away. Loading is idempotent, and a failed compile is registered too, so a
		// broken water.glsl is diagnosed once instead of every draw.
		auto& shaderLib = Application::get().getShaderLibrary();
		shaderLib.load(kWaterShaderPath);
		return shaderLib.get(kWaterShaderName);
	}

	void WaterMaterial::fillBindings(MaterialBindingSet& out) const {
		out.textures.clear();
		out.ints.clear();
		out.floats.clear();
		out.vec2s.clear();
		out.vec3s.clear();

		out.vec2s.push_back({ "u_Size", m_size });
		out.vec3s.push_back({ "u_ShallowColor", m_shallowColor });
		out.vec3s.push_back({ "u_DeepColor", m_deepColor });
		out.floats.push_back({ "u_Clarity", m_clarity });
		out.floats.push_back({ "u_DepthFade", m_depthFade });
		out.floats.push_back({ "u_BaseOpacity", m_baseOpacity });

		const int count = static_cast<int>(std::min<size_t>(m_waves.size(), kWaterWaveSlots));
		out.ints.push_back({ "u_WaveCount", count });

		// Arrays are addressed per element by name; the unpacked layout keeps the
		// shared MaterialBindingSet (float/vec2/vec3) unchanged.
		for (int i = 0; i < count; ++i) {
			const WaterWave& w = m_waves[static_cast<size_t>(i)];
			const std::string slot = std::to_string(i);
			out.vec3s.push_back({ "u_WaveDir[" + slot + "]", glm::vec3(w.dir.x, w.dir.y, w.k) });
			out.vec3s.push_back({ "u_WaveAmp[" + slot + "]", glm::vec3(w.amplitude, w.omega, w.phase) });
			out.floats.push_back({ "u_WaveQ[" + slot + "]", w.q });
		}

		// Detail-normal layer: two runtime tiling maps on units 8 and 9, clear of
		// the water pass's own scene depth (6) and environment cube (7).
		out.textures.push_back({ "u_DetailNormal0", INVALID_ASSET_HANDLE, 8,
		                         TextureTarget::Texture2D, rippleNormal0() });
		out.textures.push_back({ "u_DetailNormal1", INVALID_ASSET_HANDLE, 9,
		                         TextureTarget::Texture2D, rippleNormal1() });
		out.floats.push_back({ "u_DetailStrength", kDetailStrength });
		out.floats.push_back({ "u_DetailTiling",   kDetailTiling });
		out.vec2s.push_back({ "u_DetailScroll0",   kDetailScroll0 });
		out.vec2s.push_back({ "u_DetailScroll1",   kDetailScroll1 });
		out.vec2s.push_back({ "u_DetailFade",      kDetailFade });
	}

}
