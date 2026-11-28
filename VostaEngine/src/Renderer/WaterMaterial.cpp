#include "vepch.h"
#include "WaterMaterial.h"

#include "Core/Application.h"

#include <algorithm>
#include <cmath>

namespace ve {

	namespace {

		constexpr const char* kWaterShaderPath = "VostaEngine/resources/shaders/water.glsl";
		constexpr const char* kWaterShaderName = "water";   // ShaderLibrary key: the file stem
		constexpr float kPi = 3.14159265358979323846f;
		constexpr float kGravity = 9.81f;
		constexpr float kGoldenAngle = 2.39996323f;   // 137.5 degrees, in radians
		// Wavelength ratio between neighbouring waves: a geometric falloff covers a
		// band of scales instead of a few discrete ones (which beat visibly).
		constexpr float kWaveLengthRatio = 0.7f;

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

			const float lambda = lambda0 * std::pow(kWaveLengthRatio, static_cast<float>(i));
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

	void WaterMaterial::setSurface(const glm::vec2& size, const glm::vec3& color, float opacity) {
		m_size = size;
		m_color = color;
		m_opacity = opacity;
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
		out.vec3s.push_back({ "u_Color", m_color });
		out.floats.push_back({ "u_Opacity", m_opacity });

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
	}

}
