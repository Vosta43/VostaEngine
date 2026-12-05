#pragma once

#include "Core/Core.h"
#include "Renderer/Material.h"
#include "Renderer/Shader.h"

#include <glm.hpp>

#include <string>
#include <vector>

namespace ve {

	// Wave slots the water shader declares. Matches kMaxWaves in water.glsl.
	constexpr int kWaterWaveSlots = 8;

	// One Gerstner wave, already reduced to exactly what the vertex stage needs:
	// a unit direction, the steepness factor Q, and the three constants that make
	// the phase theta = k * dot(dir, P0) - omega * time + phase.
	struct WaterWave {
		glm::vec2 dir{ 1.0f, 0.0f };
		float amplitude = 0.0f;
		float k = 0.0f;
		float omega = 0.0f;
		float phase = 0.0f;
		float q = 0.0f;
	};

	// Derives the wave set from authored parameters: wavelengths fall off
	// geometrically, speed comes from the deep-water dispersion relation, and Q is
	// normalised so the sum of Q*k*A equals `steepness` -- the surface mapping
	// cannot fold over itself even when every crest coincides.
	VE_API std::vector<WaterWave> buildWaterWaves(float waveLength, float amplitude,
	                                              float steepness, int count,
	                                              float windDirectionDeg, float windSpeed);

	// Runtime-only surface for a water sheet. Owns no assets: the geometry is a
	// mesh the renderer generates and the shader is loaded here on first use.
	class VE_API WaterMaterial : public Material {
	public:
		void setWaves(std::vector<WaterWave> waves);
		void setSurface(const glm::vec2& size,
		                const glm::vec3& shallowColor, const glm::vec3& deepColor,
		                float clarity, float depthFade, float baseOpacity);

		Ref<Shader> getShader() override;
		void fillBindings(MaterialBindingSet& out) const override;

		const char* typeTag() const override { return "water_material"; }

		// Nothing on disk: the surface is described by the owning component.
		void serialize(Archive&) const override {}
		void deserialize(Archive&) override {}

	private:
		std::vector<WaterWave> m_waves;
		glm::vec2 m_size{ 50.0f, 50.0f };
		glm::vec3 m_shallowColor{ 0.12f, 0.45f, 0.48f };
		glm::vec3 m_deepColor{ 0.01f, 0.07f, 0.14f };
		float     m_clarity = 0.35f;
		float     m_depthFade = 0.75f;
		float     m_baseOpacity = 0.65f;
	};

}
