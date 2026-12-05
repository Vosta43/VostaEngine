#pragma once

#include <glm.hpp>
#include <gtc/type_ptr.hpp>
#include <gtc/quaternion.hpp>

#include <algorithm>
#include <cstdint>
#include <vector>

#include "Core/Core.h"
#include "Core/Types.h"
#include "Core/Json.h"
#include "Renderer/Texture.h"
#include "Core/AssetHandle.h"
#include "Core/ResourceManager.h"
#include "Core/Reflection.h"
#include "Renderer/Light.h"
#include "Renderer/Atmosphere.h"
#include "Renderer/Clouds.h"
#include "Renderer/VolumetricLight.h"
#include "Renderer/StaticMesh.h"
#include "Renderer/Material.h"
#include "Renderer/MaterialInstance.h"
#include "Core/ComponentRegistry.h"
#include "Scene/Terrain/Terrain.h"
#include "Scene/SpaceBackground.h"
#include "Audio/AudioDevice.h"
#include "Audio/SoundAsset.h"
#include "Particle/ParticleAsset.h"
#include "Particle/ParticleSystem.h"
#include "Physics/SoftBodyCollisionAsset.h"
#include "Noise/NoiseGraphResource.h"
#include "Terrain/RuleGraphResource.h"
#include "Gui/Hud/HudAsset.h"

namespace ve {

	// Asset handles persist as their registered path string and are re-resolved
	// through ResourceManager on load. An empty path means "no asset", which is
	// distinct from a path that failed to resolve (logged as a warning).
	template<typename T>
	inline void writeAssetPath(JsonWriter& w, const char* key, AssetHandle handle) {
		w.set(key, handle.isValid() ? ResourceManager::getPath<T>(handle) : std::string());
	}

	template<typename T>
	inline AssetHandle readAssetPath(const JsonReader& r, const char* key) {
		const std::string path = r.getString(key, std::string());
		if (path.empty())
			return INVALID_ASSET_HANDLE;
		AssetHandle handle = ResourceManager::load<T>(path);
		if (!handle.isValid())
			VE_CORE_WARN_PRINT("Scene load: could not resolve asset '%s'", path.c_str());
		return handle;
	}

	VESTRUCT(NameComponent)
	struct NameComponent {
		VEPROPERTY(NameComponent,std::string,name,"Name","type=input")
		std::string name;
		NameComponent()
			:name("entity") {

		}
		NameComponent(const std::string name)
			:name(name) {

		}

		void serialize(JsonWriter& w) const {
			w.set("name", name);
		}

		void deserialize(const JsonReader& r) {
			name = r.getString("name", name);
		}

	};
	VECOMPONENT(NameComponent, "Name", "Core")

	VESTRUCT(TransformComponent)
	struct TransformComponent {
		// TODO: replicated for the demo only -- not settled, and inert unless a NetSession runs.

		// Authoritative world position. Double under VE_LARGE_WORLD_COORDINATES, so a
		// planet-scale coordinate survives storage; the render path narrows it only
		// after subtracting the frame's origin.
		VEPROPERTY(TransformComponent, ve::Vec3, position, "position", "type=drag,net=replicated")
		ve::Vec3 position{ 0.0 };

		// Orientation and scale stay float32: both are O(1) and carry no precision
		// risk -- only translation grows with the world.
		VEPROPERTY(TransformComponent, glm::quat, rotation, "rotation", "type=drag,net=replicated")
		glm::quat rotation{ 1.0f, 0.0f, 0.0f, 0.0f };

		VEPROPERTY(TransformComponent, glm::vec3, scale, "scale", "type=drag,net=replicated")
		glm::vec3 scale{ 1.0f };

		TransformComponent() = default;

		// Rotation * scale, in render space. The render path pairs this with the
		// authoritative position minus the frame's origin (see DrawMeshCommand), so
		// no world-magnitude translation ever reaches the GPU.
		glm::mat4 matrixRS() const {
			glm::mat4 m = glm::mat4_cast(rotation);
			m[0] *= scale.x;
			m[1] *= scale.y;
			m[2] *= scale.z;
			return m;
		}

		// Fully composed world matrix, for callers that genuinely work in absolute
		// space (picking, editor overlays). Lossy far from the origin -- not the
		// render path.
		glm::mat4 matrix() const {
			glm::mat4 m = matrixRS();
			m[3] = glm::vec4(glm::vec3(position), 1.0f);
			return m;
		}

		void serialize(JsonWriter& w) const {
			w.set("position", position);
			w.set("rotation", rotation);
			w.set("scale", scale);
		}

		void deserialize(const JsonReader& r) {
			position = ve::Vec3(r.getVec3d("position", glm::dvec3(position)));
			rotation = r.getQuat("rotation", rotation);
			scale = r.getVec3("scale", scale);
		}

	};
	VECOMPONENT(TransformComponent, "Transform", "Core")
	// DEBUG
	VESTRUCT(Abilities)
	struct Abilities{
		VEPROPERTY(Abilities, float, atk, "atk", "type=drag,minValue=0,maxValue=10")
		float atk;
	
		VEPROPERTY(Abilities, float, defense, "defense", "type=drag,minValue=0,maxValue=10")
		float defense;

	};
	// DEBUG: replication test fixture only -- no engine or gameplay system reads it.
	VESTRUCT(Player)
	struct Player {
		VEPROPERTY(Player, float, health, "health", "type=drag,minValue=0,maxValue=100,net=replicated")
		float health;

		VEPROPERTY(Player, std::string, name, "name", "type=input")
		std::string name;

		VEPROPERTY(Player, Abilities, abilities, "abilities", "")
		Abilities abilities;
		
		Player()
			:health(100), name("Vosta") {

		}
	};

	VESTRUCT(LightComponent)
	struct LightComponent {
		AssetHandle lightHandle;

		VEPROPERTY(LightComponent,Light,light,"light","type=drag")
		Light light;
		LightComponent() = default;

		LightComponent(AssetHandle lightHandle)
			:lightHandle(lightHandle){

		}

		void serialize(JsonWriter& w) const {
			w.beginObject("light");
			light.serialize(w);
			w.end();
		}

		void deserialize(const JsonReader& r) {
			light.deserialize(r.child("light"));
		}
	};
	VECOMPONENT(LightComponent, "Light", "Rendering")

	VESTRUCT(SubmeshEntry)
		struct SubmeshEntry {
		std::string name;
		AssetHandle materialHandle;

		void serialize(JsonWriter& w) const {
			w.set("name", name);
			writeAssetPath<Material>(w, "material", materialHandle);
		}

		void deserialize(const JsonReader& r) {
			name = r.getString("name", std::string());
			materialHandle = readAssetPath<Material>(r, "material");
		}
	};

	VESTRUCT(StaticMeshComponent)
	struct StaticMeshComponent {
		VEPROPERTY(StaticMeshComponent, AssetHandle, staticMeshHandle, "static mesh", "type=mesh")
		AssetHandle staticMeshHandle;
		VEPROPERTY(StaticMeshComponent, AssetHandle, materialHandle, "material", "type=material")
		AssetHandle materialHandle;

		// Bitmask; RenderLayer::Default (see RenderContext.h).
		VEPROPERTY(StaticMeshComponent, int, renderLayer, "Render Layer", "type=drag,speed=1,minValue=0,maxValue=65535")
		int renderLayer = 1;

		// Shift the screen-space error budget by whole LOD levels: +1 keeps one
		// level finer (more triangles) at the same distance, -1 one coarser.
		VEPROPERTY(StaticMeshComponent, int, lodBias, "LOD Bias", "type=drag,speed=1,minValue=-8,maxValue=8,format=%.0f")
		int lodBias = 0;

		std::vector<SubmeshEntry> submeshEntries;

		StaticMeshComponent() = default;
	
		StaticMeshComponent(AssetHandle staticMeshHandle)
			:staticMeshHandle(staticMeshHandle) {

		}

		StaticMeshComponent(AssetHandle staticMeshHandle, AssetHandle materialHandle)
			:staticMeshHandle(staticMeshHandle),materialHandle(materialHandle) {

		}

		void serialize(JsonWriter& w) const {
			writeAssetPath<StaticMesh>(w, "staticMesh", staticMeshHandle);
			writeAssetPath<Material>(w, "material", materialHandle);
			w.set("renderLayer", renderLayer);
			w.set("lodBias", lodBias);

			w.beginArray("submeshes", submeshEntries.size());
			for (const auto& entry : submeshEntries) {
				w.beginObject();
				entry.serialize(w);
				w.end();
			}
			w.end();
		}

		void deserialize(const JsonReader& r) {
			staticMeshHandle = readAssetPath<StaticMesh>(r, "staticMesh");
			materialHandle = readAssetPath<Material>(r, "material");
			renderLayer = r.getInt("renderLayer", renderLayer);
			lodBias = r.getInt("lodBias", lodBias);

			const size_t submeshCount = r.arraySize("submeshes");
			submeshEntries.resize(submeshCount);
			for (size_t i = 0; i < submeshCount; ++i) {
				submeshEntries[i].deserialize(r.at("submeshes", i));
			}
		}

	};
	VECOMPONENT(StaticMeshComponent, "Static Mesh", "Rendering")

	VESTRUCT(SkyBoxComponent)
	struct SkyBoxComponent {
		VEPROPERTY(SkyBoxComponent, AssetHandle, textureCubeMapHandle, "textureCubeMapHandle","type=skyboxtexture")
		AssetHandle textureCubeMapHandle;

		SkyBoxComponent() = default;

		SkyBoxComponent(AssetHandle textureCubeMapHandle)
			:textureCubeMapHandle(textureCubeMapHandle) {

		}
		void serialize(JsonWriter& w) const {
			writeAssetPath<TextureCubeMap>(w, "texture", textureCubeMapHandle);
		}

		void deserialize(const JsonReader& r) {
			textureCubeMapHandle = readAssetPath<TextureCubeMap>(r, "texture");
		}
	};
	VECOMPONENT(SkyBoxComponent, "Skybox", "Rendering")

	// A Gerstner wave sheet. The renderer generates the grid from `subdivisions`
	// and displaces it in the vertex stage, so only the authored parameters live
	// here; the mesh and material are runtime-only.
	VESTRUCT(WaterComponent)
	struct WaterComponent {
		VEPROPERTY(WaterComponent, glm::vec2, size, "Size (m)", "type=drag,minValue=0.1,speed=1")
		glm::vec2 size{ 50.0f, 50.0f };

		// Grid resolution. The shortest expressible wavelength is a few cells wide;
		// golden-ratio falloff reaches short wavelengths fast, so this is kept high
		// enough that the smallest geometric wave still spans several cells.
		VEPROPERTY(WaterComponent, int, subdivisions, "Subdivisions", "type=drag,minValue=2,maxValue=512,format=%.0f")
		int subdivisions = 128;

		// Wavelength of the dominant wave (m). The rest fall off geometrically.
		VEPROPERTY(WaterComponent, float, waveLength, "Wave Length (m)", "type=drag,minValue=0.1,speed=0.1")
		float waveLength = 8.0f;

		VEPROPERTY(WaterComponent, float, amplitude, "Amplitude (m)", "type=drag,minValue=0,speed=0.01")
		float amplitude = 0.6f;

		// Total steepness in [0,1]. At 1 the sharpest crest is just short of folding
		// over itself, which is the physical limit of a Gerstner sum.
		VEPROPERTY(WaterComponent, float, steepness, "Steepness", "type=drag,minValue=0,maxValue=1,speed=0.01")
		float steepness = 0.6f;

		VEPROPERTY(WaterComponent, int, waveCount, "Wave Count", "type=drag,minValue=1,maxValue=8,format=%.0f")
		int waveCount = 4;

		VEPROPERTY(WaterComponent, float, windDirection, "Wind Direction (deg)", "type=drag,minValue=0,maxValue=360,speed=1")
		float windDirection = 0.0f;

		// Scales every wave's phase speed; the dispersion relation is untouched.
		VEPROPERTY(WaterComponent, float, windSpeed, "Wind Speed", "type=drag,minValue=0,maxValue=8,speed=0.01")
		float windSpeed = 1.0f;

		// Optics: the body colour is a Beer-Lambert mix between what a thin path
		// shows (bottom) and what a long path saturates to (scattered deep water).
		VEPROPERTY(WaterComponent, glm::vec3, shallowColor, "Shallow Color", "type=drag")
		glm::vec3 shallowColor{ 0.12f, 0.45f, 0.48f };

		VEPROPERTY(WaterComponent, glm::vec3, deepColor, "Deep Color", "type=drag")
		glm::vec3 deepColor{ 0.01f, 0.07f, 0.14f };

		// Extinction in 1/m: how fast the body colour saturates with thickness.
		VEPROPERTY(WaterComponent, float, clarity, "Clarity (1/m)", "type=drag,minValue=0.001,speed=0.01")
		float clarity = 0.35f;

		// Soft shore band: opacity fades to zero over this many metres of thickness.
		VEPROPERTY(WaterComponent, float, depthFade, "Depth Fade (m)", "type=drag,minValue=0.01,speed=0.05")
		float depthFade = 0.75f;

		VEPROPERTY(WaterComponent, float, baseOpacity, "Base Opacity", "type=drag,minValue=0,maxValue=1,speed=0.01")
		float baseOpacity = 0.65f;

		// Runtime-only, built on the render path and never serialized. The wave
		// material is not cached here: an entity duplicate would share it and the
		// two draws would overwrite each other's uniforms.
		Ref<StaticMesh>    mesh;
		int                builtSubdivisions = -1;

		void serialize(JsonWriter& w) const {
			w.set("size", size);
			w.set("subdivisions", subdivisions);
			w.set("waveLength", waveLength);
			w.set("amplitude", amplitude);
			w.set("steepness", steepness);
			w.set("waveCount", waveCount);
			w.set("windDirection", windDirection);
			w.set("windSpeed", windSpeed);
			w.set("shallowColor", shallowColor);
			w.set("deepColor", deepColor);
			w.set("clarity", clarity);
			w.set("depthFade", depthFade);
			w.set("baseOpacity", baseOpacity);
		}

		void deserialize(const JsonReader& r) {
			size = r.getVec2("size", size);
			subdivisions = r.getInt("subdivisions", subdivisions);
			waveLength = r.getFloat("waveLength", waveLength);
			amplitude = r.getFloat("amplitude", amplitude);
			steepness = r.getFloat("steepness", steepness);
			waveCount = r.getInt("waveCount", waveCount);
			windDirection = r.getFloat("windDirection", windDirection);
			windSpeed = r.getFloat("windSpeed", windSpeed);
			shallowColor = r.getVec3("shallowColor", shallowColor);
			deepColor = r.getVec3("deepColor", deepColor);
			clarity = r.getFloat("clarity", clarity);
			depthFade = r.getFloat("depthFade", depthFade);
			baseOpacity = r.getFloat("baseOpacity", baseOpacity);

			// Force the grid to be rebuilt: this instance never had one.
			builtSubdivisions = -1;
		}
	};
	VECOMPONENT(WaterComponent, "Water", "Rendering")

	// The game camera as scene data. Holds intrinsics only: the pose lives on the
	// entity's TransformComponent (view = inverse(transform)), unless a follow
	// target rebuilds it. Per-view render state (TAA jitter history) stays on the
	// runtime Camera, not here.
	VESTRUCT(CameraComponent)
	struct CameraComponent {
		VEPROPERTY(CameraComponent, float, fov, "FOV", "type=drag,minValue=1,maxValue=179")
		float fov = 45.0f;

		VEPROPERTY(CameraComponent, float, nearPlane, "Near Plane", "type=drag,minValue=0.01,maxValue=100")
		float nearPlane = 0.1f;

		VEPROPERTY(CameraComponent, float, farPlane, "Far Plane", "type=drag,minValue=1,maxValue=100000")
		float farPlane = 1200.0f;

		VEPROPERTY(CameraComponent, bool, perspective, "Perspective", "type=bool")
		bool perspective = true;

		// The view renders from the primary camera; extra cameras can coexist.
		VEPROPERTY(CameraComponent, bool, primary, "Primary", "type=bool")
		bool primary = true;

		// Chase rig, off while followTarget is empty. Non-empty names an entity
		// (NameComponent) whose live pose the view rebuilds the camera from each
		// frame: followOffset is in the target's local space (+Z is behind, since
		// the engine's forward is -Z), and this entity's rotation stays a local
		// mount angle. Its own position is then ignored, so dragging the camera
		// entity does not move a followed view.
		VEPROPERTY(CameraComponent, std::string, followTarget, "Follow Target", "type=input")
		std::string followTarget;

		VEPROPERTY(CameraComponent, glm::vec3, followOffset, "Follow Offset", "type=drag")
		glm::vec3 followOffset{ 0.0f, 3.0f, 9.0f };

		// When set, the follow rig takes only the target's heading and keeps the
		// horizon level, so a tumbling or airborne body never rolls the view.
		VEPROPERTY(CameraComponent, bool, followYawOnly, "Follow Yaw Only", "type=bool")
		bool followYawOnly = false;

		CameraComponent() = default;

		void serialize(JsonWriter& w) const {
			w.set("fov", fov);
			w.set("near", nearPlane);
			w.set("far", farPlane);
			w.set("perspective", perspective);
			w.set("primary", primary);
			w.set("followTarget", followTarget);
			w.set("followOffset", followOffset);
			w.set("followYawOnly", followYawOnly);
		}

		void deserialize(const JsonReader& r) {
			fov = r.getFloat("fov", fov);
			nearPlane = r.getFloat("near", nearPlane);
			farPlane = r.getFloat("far", farPlane);
			perspective = r.getBool("perspective", perspective);
			primary = r.getBool("primary", primary);
			followTarget = r.getString("followTarget", followTarget);
			followOffset = r.getVec3("followOffset", followOffset);
			followYawOnly = r.getBool("followYawOnly", followYawOnly);
		}
	};
	VECOMPONENT(CameraComponent, "Camera", "Rendering")

	VESTRUCT(SpriteRendererComponent)
	struct SpriteRendererComponent {
		
		VEPROPERTY(SpriteRendererComponent, AssetHandle, textureHandle, "textureHandle", "type=texture")
		AssetHandle textureHandle;
		glm::vec2 size;

		// Bitmask; RenderLayer::Transparent (see RenderContext.h).
		VEPROPERTY(SpriteRendererComponent, int, renderLayer, "Render Layer", "type=drag,speed=1,minValue=0,maxValue=65535")
		int renderLayer = 2;
		
		SpriteRendererComponent() = default;
		SpriteRendererComponent(const glm::vec2& size, AssetHandle textureHandle)
			: size(size), textureHandle(textureHandle) {
		}


		void serialize(JsonWriter& w) const {
			w.set("size", size);
			writeAssetPath<Texture2D>(w, "texture", textureHandle);
			w.set("renderLayer", renderLayer);
		}

		void deserialize(const JsonReader& r) {
			size = r.getVec2("size", size);
			textureHandle = readAssetPath<Texture2D>(r, "texture");
			renderLayer = r.getInt("renderLayer", renderLayer);
		}

	};
	VECOMPONENT(SpriteRendererComponent, "Sprite", "Rendering")

	VESTRUCT(AtmosphereComponent)
	struct AtmosphereComponent {
		VEPROPERTY(AtmosphereComponent, AtmosphereParams, atmosphere, "atmosphere", "type=drag")
		AtmosphereParams atmosphere;

		VEPROPERTY(AtmosphereComponent, CloudParams, clouds, "clouds", "type=drag")
		CloudParams clouds;

		AtmosphereComponent() = default;

		void serialize(JsonWriter& w) const {
			w.beginObject("atmosphere");
			atmosphere.serialize(w);
			w.end();

			w.beginObject("clouds");
			clouds.serialize(w);
			w.end();
		}

		void deserialize(const JsonReader& r) {
			atmosphere.deserialize(r.child("atmosphere"));
			clouds.deserialize(r.child("clouds"));
		}
	};
	VECOMPONENT(AtmosphereComponent, "Atmosphere", "Environment")

	// Optional sun god-rays. Standalone from the atmosphere: the pass reads the
	// scene's shadow cascades, which themselves only exist when an atmosphere
	// (and thus the sun) is present, so this is a no-op without one.
	VESTRUCT(VolumetricLightComponent)
	struct VolumetricLightComponent {
		VEPROPERTY(VolumetricLightComponent, bool, enabled, "Enabled", "type=bool")
		bool enabled = true;

		VEPROPERTY(VolumetricLightComponent, VolumetricLightParams, params, "params", "type=drag")
		VolumetricLightParams params;

		VolumetricLightComponent() = default;

		void serialize(JsonWriter& w) const {
			w.set("enabled", enabled);
			w.beginObject("params");
			params.serialize(w);
			w.end();
		}

		void deserialize(const JsonReader& r) {
			enabled = r.getBool("enabled", enabled);
			params.deserialize(r.child("params"));
		}
	};
	VECOMPONENT(VolumetricLightComponent, "Volumetric Light", "Environment")

	// Direction-only space background (star field), composited behind the
	// atmosphere in the HDR pass. No transform: the sky is infinitely far away.
	VESTRUCT(SpaceBackgroundComponent)
	struct SpaceBackgroundComponent {
		VEPROPERTY(SpaceBackgroundComponent, SpaceBackgroundParams, background, "background", "type=drag")
		SpaceBackgroundParams background;

		void serialize(JsonWriter& w) const {
			w.beginObject("background");
			background.serialize(w);
			w.end();
		}

		void deserialize(const JsonReader& r) {
			background.deserialize(r.child("background"));
		}
	};
	VECOMPONENT(SpaceBackgroundComponent, "Space Background", "Environment")

// Plays one particle effect at the entity's position. The simulation instance is
// runtime-only: it is built on the first tick, rebuilt when the asset changes, and
// deliberately NOT copied — duplicating an entity starts a fresh emitter instead
// of aliasing the source's state.
VESTRUCT(ParticleComponent)
	struct ParticleComponent {
		// Empty plays the built-in default stack, so a freshly created particle
		// entity emits something before an asset is assigned.
		VEPROPERTY(ParticleComponent, AssetHandle, assetHandle, "Particle Asset", "type=particle")
		AssetHandle assetHandle;

		VEPROPERTY(ParticleComponent, bool, playing, "Playing", "type=bool")
		bool playing = true;

		VEPROPERTY(ParticleComponent, float, timeScale, "Time Scale", "type=drag,minValue=0,maxValue=10,speed=0.01")
		float timeScale = 1.0f;

		VEPROPERTY(ParticleComponent, glm::vec4, tint, "Tint", "type=drag")
		glm::vec4 tint = glm::vec4(0.55f, 0.75f, 1.0f, 1.0f);

		// World units; billboards are camera-facing quads of this edge length.
		VEPROPERTY(ParticleComponent, float, particleSize, "Particle Size", "type=drag,minValue=0.01,maxValue=1000,speed=0.5")
		float particleSize = 30.0f;

		ParticleComponent() = default;
		ParticleComponent(const ParticleComponent& other) { copyAuthored(other); }
		ParticleComponent& operator=(const ParticleComponent& other) {
			if (this != &other) {
				resetRuntime();
				copyAuthored(other);
			}
			return *this;
		}
		ParticleComponent(ParticleComponent&&) = default;
		ParticleComponent& operator=(ParticleComponent&&) = default;

		void tick(float dt);
		// Drops the simulation; the next tick restarts it.
		void reset() { resetRuntime(); }

		// Null until the first tick, or while the asset is unavailable.
		const EmitterAsset* emitterAsset() const;
		const ParticleDataSet* particleData() const;

		void serialize(JsonWriter& w) const {
			writeAssetPath<ParticleAsset>(w, "particle", assetHandle);
			w.set("playing", playing);
			w.set("timeScale", timeScale);
			w.set("tint", tint);
			w.set("particleSize", particleSize);
		}

		void deserialize(const JsonReader& r) {
			assetHandle = readAssetPath<ParticleAsset>(r, "particle");
			playing = r.getBool("playing", playing);
			timeScale = r.getFloat("timeScale", timeScale);
			tint = r.getVec4("tint", tint);
			particleSize = r.getFloat("particleSize", particleSize);
			resetRuntime();
		}

	private:
		void copyAuthored(const ParticleComponent& other) {
			assetHandle = other.assetHandle;
			playing = other.playing;
			timeScale = other.timeScale;
			tint = other.tint;
			particleSize = other.particleSize;
		}

		void resetRuntime() {
			m_system.reset();
			m_asset.reset();
			m_builtHandle = AssetHandle();
			m_builtRevision = 0;
			m_builtFallback = false;
		}

		void rebuild();

		Scope<ParticleSystemInstance> m_system;
		// Held so a residency eviction cannot drop the program under a live sim.
		Ref<ParticleAsset> m_asset;
		AssetHandle m_builtHandle;
		uint64_t m_builtRevision = 0;
		// The system runs the built-in emitter because the assigned asset was not
		// available; tick() keeps retrying it.
		bool m_builtFallback = false;
	};
VECOMPONENT(ParticleComponent, "Particle", "Effects")

	// Plays a sound through the engine mixer at the entity's position. The voice
	// itself lives in AudioDevice: only its id is stored here, and it is
	// runtime state that neither copies nor serializes.
	VESTRUCT(AudioSourceComponent)
	struct AudioSourceComponent {
		VEPROPERTY(AudioSourceComponent, AssetHandle, soundHandle, "Sound", "type=sound")
		AssetHandle soundHandle;

		VEPROPERTY(AudioSourceComponent, bool, playOnStart, "Play On Start", "type=bool")
		bool playOnStart = true;

		VEPROPERTY(AudioSourceComponent, bool, loop, "Loop", "type=bool")
		bool loop = false;

		VEPROPERTY(AudioSourceComponent, float, volume, "Volume", "type=drag,minValue=0,maxValue=4,speed=0.01")
		float volume = 1.0f;

		VEPROPERTY(AudioSourceComponent, float, pitch, "Pitch", "type=drag,minValue=0.01,maxValue=4,speed=0.01")
		float pitch = 1.0f;

		VEPROPERTY(AudioSourceComponent, bool, spatial, "Spatial", "type=bool")
		bool spatial = true;

		VEPROPERTY(AudioSourceComponent, float, minDistance, "Min Distance", "type=drag,minValue=0,speed=0.1")
		float minDistance = 1.0f;

		VEPROPERTY(AudioSourceComponent, float, maxDistance, "Max Distance", "type=drag,minValue=0,speed=1")
		float maxDistance = 1000.0f;

		VEPROPERTY(AudioSourceComponent, int, bus, "Bus", "type=combo,options=SFX|Music|UI")
		int bus = 0;

		AudioSourceComponent() = default;
		AudioSourceComponent(const AudioSourceComponent& other) { copyAuthored(other); }
		AudioSourceComponent& operator=(const AudioSourceComponent& other) {
			if (this != &other) {
				stop();
				copyAuthored(other);
			}
			return *this;
		}
		// Transfer, not copy: the registry swaps components while erasing, and
		// two ids for one voice would double-free it in the destructors.
		AudioSourceComponent(AudioSourceComponent&& other) noexcept { moveFrom(other); }
		AudioSourceComponent& operator=(AudioSourceComponent&& other) noexcept {
			if (this != &other) {
				stop();
				moveFrom(other);
			}
			return *this;
		}
		~AudioSourceComponent() { stop(); }

		// Retries until the asset is resident, then keeps the voice's parameters
		// in sync with the authored fields. Exported because the inline
		// destructor/assignment in consumer modules call stop().
		VE_API void tick(const Vec3& worldPosition);
		VE_API void play(const Vec3& worldPosition);
		VE_API void stop();
		VE_API bool isPlaying() const;

		void serialize(JsonWriter& w) const {
			writeAssetPath<SoundAsset>(w, "sound", soundHandle);
			w.set("playOnStart", playOnStart);
			w.set("loop", loop);
			w.set("volume", volume);
			w.set("pitch", pitch);
			w.set("spatial", spatial);
			w.set("minDistance", minDistance);
			w.set("maxDistance", maxDistance);
			w.set("bus", bus);
		}

		void deserialize(const JsonReader& r) {
			stop();
			soundHandle = readAssetPath<SoundAsset>(r, "sound");
			playOnStart = r.getBool("playOnStart", playOnStart);
			loop = r.getBool("loop", loop);
			volume = r.getFloat("volume", volume);
			pitch = r.getFloat("pitch", pitch);
			spatial = r.getBool("spatial", spatial);
			minDistance = r.getFloat("minDistance", minDistance);
			maxDistance = r.getFloat("maxDistance", maxDistance);
			bus = r.getInt("bus", bus);
			resetRuntime();
		}

	private:
		AudioVoiceParams voiceParams() const;

		void copyAuthored(const AudioSourceComponent& other) {
			soundHandle = other.soundHandle;
			playOnStart = other.playOnStart;
			loop = other.loop;
			volume = other.volume;
			pitch = other.pitch;
			spatial = other.spatial;
			minDistance = other.minDistance;
			maxDistance = other.maxDistance;
			bus = other.bus;
			resetRuntime();
		}

		void moveFrom(AudioSourceComponent& other) {
			copyAuthored(other);
			m_voiceId = other.m_voiceId;
			m_wantPlay = other.m_wantPlay;
			m_armed = other.m_armed;
			other.m_voiceId = 0;
			other.m_wantPlay = false;
			other.m_armed = false;
		}

		void resetRuntime() {
			m_voiceId = 0;
			m_wantPlay = false;
			m_armed = true;
		}

		uint32_t m_voiceId = 0;
		// A start was requested but no voice exists yet (asset still loading).
		bool m_wantPlay = false;
		// playOnStart has not been evaluated for this runtime instance.
		bool m_armed = true;
	};
VECOMPONENT(AudioSourceComponent, "Audio Source", "Audio")

	// Screen-space HUD: one authored Vellum widget tree, referenced as a
	// .veasset and drawn over the scene while a play session is live.
	VESTRUCT(HudComponent)
	struct HudComponent {
		VEPROPERTY(HudComponent, AssetHandle, hudHandle, "HUD", "type=hud")
		AssetHandle hudHandle;

		void serialize(JsonWriter& w) const {
			writeAssetPath<HudAsset>(w, "hud", hudHandle);
		}

		void deserialize(const JsonReader& r) {
			hudHandle = readAssetPath<HudAsset>(r, "hud");
		}
	};
	VECOMPONENT(HudComponent, "HUD", "UI")

	// Runtime quadtree LOD object; not serialized (rebuilt from the heightmap).
	class QuadTreeTerrain;
	// Runtime background-build queue; not serialized (see TerrainBuildQueue.h).
	class TerrainBuildQueue;

	// One owner for a batch of terrain tiles: the shared source, material and LOD
	// parameters live here once, and every tile reads them. Mirrors Unity's
	// TerrainGroup / UE's landscape info object.
	VESTRUCT(TerrainSystemComponent)
	struct TerrainSystemComponent {

		// A noise graph, baked in place at mesh-build time and shared by every tile.
		// When set it takes priority over a tile's own height map.
		VEPROPERTY(TerrainSystemComponent, AssetHandle, noiseGraphHandle, "Noise Graph", "type=noise")
		AssetHandle noiseGraphHandle;

		// Square resolution the noise graph is sampled at; sets the shared coverage
		// in chunks, not the world scale (that stays tileSize).
		VEPROPERTY(TerrainSystemComponent, int, noiseResolution, "Noise Resolution", "type=drag,speed=1,minValue=16,maxValue=4096")
		int noiseResolution = 256;

		VEPROPERTY(TerrainSystemComponent, AssetHandle, materialHandle, "Material", "type=material")
		AssetHandle materialHandle;

		// Optional rule graph that bakes how the shared material's layers are placed:
		// it reads terrain attributes (height/slope/curvature) at each texel and writes
		// the layer weights. Terrain PCG, so it sits here next to the height source
		// rather than on the material. Unset = the layers' own slope/height/noise
		// scalars drive the blend.
		VEPROPERTY(TerrainSystemComponent, AssetHandle, ruleGraphHandle, "Material Rule Graph", "type=terrain_rule")
		AssetHandle ruleGraphHandle;

		// Field units (world metres for a noise field) the globe's whole equirectangular
		// map spans -- a texel's (u, v) reads the same 2D field the chart terrain uses,
		// at globeNoiseScale * (u, v). Zones around the sphere ~= globeNoiseScale * the
		// field's dominant frequency, so this sets band density; the chart terrain
		// samples the field directly in world XZ and ignores this.
		VEPROPERTY(TerrainSystemComponent, float, globeNoiseScale, "Globe Noise Scale", "type=drag,speed=1,minValue=1,maxValue=50000")
		float globeNoiseScale = 200000.0f;

		VEPROPERTY(TerrainSystemComponent, float, tileSize, "Tile Size", "type=drag,minValue=0.1,maxValue=100.0")
		float tileSize = 1.0f;

		VEPROPERTY(TerrainSystemComponent, float, heightScale, "Height Scale", "type=drag,minValue=0.01,maxValue=100.0")
		float heightScale = 1.0f;

		// --- Quadtree LOD, shared by every tile ---
		// The deepest level samples the source at its native stride; every chunk
		// keeps `segments` divisions per edge.
		VEPROPERTY(TerrainSystemComponent, int, maxDepth, "Max LOD Depth", "type=drag,speed=1,minValue=1,maxValue=12")
		int maxDepth = 6;

		VEPROPERTY(TerrainSystemComponent, int, segments, "Chunk Segments", "type=drag,speed=1,minValue=2,maxValue=64")
		int segments = 32;

		// Subdivide a node while dist(camera, node) < nodeWorldSize * lodDetail.
		VEPROPERTY(TerrainSystemComponent, float, lodDetail, "LOD Detail", "type=drag,minValue=1,maxValue=128")
		float lodDetail = 16.0f;

		// Chunks farther than this (world units) from the camera are culled.
		VEPROPERTY(TerrainSystemComponent, float, renderDistance, "LOD Render Distance", "type=drag,minValue=100,maxValue=100000")
		float renderDistance = 10000.0f;

		// --- Distance streaming ---
		// Off: the tile set is whatever the author placed. On: the renderer keeps
		// the tiles inside streamRadiusTiles of the rendering camera's grid cell
		// alive, so the terrain follows the view. Needs a source that spans the
		// world -- the noise graph -- because a streamed tile carries no height map
		// of its own; with only per-tile height maps this does nothing.
		VEPROPERTY(TerrainSystemComponent, bool, bDistanceStreaming, "Distance Streaming", "type=bool")
		bool bDistanceStreaming = false;

		VEPROPERTY(TerrainSystemComponent, int, streamRadiusTiles, "Stream Radius", "type=drag,speed=1,minValue=0,maxValue=32")
		int streamRadiusTiles = 2;

		// Tiles kept past the radius before they are destroyed, so a camera sitting
		// on a grid boundary does not create and destroy tiles every frame.
		VEPROPERTY(TerrainSystemComponent, int, streamUnloadPadTiles, "Stream Unload Pad", "type=drag,speed=1,minValue=0,maxValue=8")
		int streamUnloadPadTiles = 1;

		// Tiles brought in per frame. Since a tile's mesh is generated off the render
		// thread, this is now how fast the window grows, not how hard it hitches.
		VEPROPERTY(TerrainSystemComponent, int, streamBuildBudget, "Stream Build Budget", "type=drag,speed=1,minValue=1,maxValue=16")
		int streamBuildBudget = 1;

		// Painted control maps, persisted as a "<scene>_terrain.veasset" sidecar;
		// the handle keeps the weight buffers out of the .veworld.
		AssetHandle terrainDataHandle;
		// Runtime cache of the above; never serialized.
		Ref<TerrainDataResource> terrainData;

		// Background tile builds, created on the first async build; never serialized.
		Ref<TerrainBuildQueue> builds;

		TerrainSystemComponent() = default;

		void serialize(JsonWriter& w) const {
			writeAssetPath<NoiseGraphResource>(w, "noiseGraph", noiseGraphHandle);
			writeAssetPath<Material>(w, "material", materialHandle);
			writeAssetPath<TerrainRuleGraphResource>(w, "ruleGraph", ruleGraphHandle);
			writeAssetPath<TerrainDataResource>(w, "terrainData", terrainDataHandle);

			w.set("noiseResolution", noiseResolution);
			w.set("globeNoiseScale", globeNoiseScale);
			w.set("tileSize", tileSize);
			w.set("heightScale", heightScale);
			w.set("maxDepth", maxDepth);
			w.set("segments", segments);
			w.set("lodDetail", lodDetail);
			w.set("renderDistance", renderDistance);
			w.set("distanceStreaming", bDistanceStreaming);
			w.set("streamRadiusTiles", streamRadiusTiles);
			w.set("streamUnloadPadTiles", streamUnloadPadTiles);
			w.set("streamBuildBudget", streamBuildBudget);
		}

		void deserialize(const JsonReader& r) {
			noiseGraphHandle = readAssetPath<NoiseGraphResource>(r, "noiseGraph");
			materialHandle = readAssetPath<Material>(r, "material");
			ruleGraphHandle = readAssetPath<TerrainRuleGraphResource>(r, "ruleGraph");
			terrainDataHandle = readAssetPath<TerrainDataResource>(r, "terrainData");

			noiseResolution = r.getInt("noiseResolution", noiseResolution);
			globeNoiseScale = r.getFloat("globeNoiseScale", globeNoiseScale);
			tileSize = r.getFloat("tileSize", tileSize);
			heightScale = r.getFloat("heightScale", heightScale);
			maxDepth = r.getInt("maxDepth", maxDepth);
			segments = r.getInt("segments", segments);
			lodDetail = r.getFloat("lodDetail", lodDetail);
			renderDistance = r.getFloat("renderDistance", renderDistance);
			bDistanceStreaming = r.getBool("distanceStreaming", bDistanceStreaming);
			streamRadiusTiles = r.getInt("streamRadiusTiles", streamRadiusTiles);
			streamUnloadPadTiles = r.getInt("streamUnloadPadTiles", streamUnloadPadTiles);
			streamBuildBudget = r.getInt("streamBuildBudget", streamBuildBudget);
		}

	};
	VECOMPONENT(TerrainSystemComponent, "TerrainSystem", "Environment")

	VESTRUCT(TerrainComponent)
	struct TerrainComponent {

		// Optional per-tile height map. The group's shared noise graph wins when it
		// has one; otherwise each tile bakes its own from this.
		VEPROPERTY(TerrainComponent, AssetHandle, heightMapHandle, "Height Map", "type=texture")
		AssetHandle heightMapHandle;

		// This tile's place in the terrain grid, and its only identity.
		VEPROPERTY(TerrainComponent, glm::ivec2, tileCoord, "Tile Coord", "type=drag,speed=1")
		glm::ivec2 tileCoord = glm::ivec2(0);

		// Generated mesh, owned by the component. It deliberately does not live in
		// the path-keyed ResourceManager: a PIE clone reuses the authored entity ids,
		// so a synthetic per-id key would collide across the two scenes.
		Ref<StaticMesh> mesh;
		// Runtime quadtree LOD object owning the shared mesh + per-chunk ranges.
		// Null until the Generate button builds it; never serialized.
		Ref<QuadTreeTerrain> quadtree;

		// Per-instance material view carrying this terrain's control map. Runtime
		// only — rebuilt by TerrainTile::ensureMaterialInstance; the system's material
		// stays the authored reference, materialInstanceBase is what the view was
		// last built from.
		AssetHandle materialInstanceBase;
		Ref<MaterialInstance> materialInstance;

		// --- Material paint brush ---
		// CPU mirror of the height field the mesh was built from, in raw
		// normalized units (world Y = value * heightScale). Rebuilt alongside the
		// mesh so the brush can raycast against the surface it is drawing on.
		std::vector<float> heightField;
		int heightRes = 0;

		// Painted weights live in the system's TerrainDataResource (keyed by this
		// tile's coordinate); the tile keeps only the GPU map uploaded from it.
		// Component-owned, for the same reason as `mesh`.
		Ref<Texture2DArray> weightMap;
		// Set when the brush mutates this tile's weights; uploads then clears it.
		bool bWeightsDirty = false;

		// Key of the inputs the tile's weights were last baked from: the height
		// field, the rule graph (if any) and the layers' scalar rules. Runtime
		// only: 0 means "no bake yet"; a mismatch triggers a re-bake. The bake
		// overwrites the whole map, so it also wipes painted coverage.
		uint64_t weightBakeKey = 0;

		bool bDirty = true;
		// Mesh-build key; the mesh is rebuilt when the live inputs hash differently.
		uint64_t builtKey = 0;

		// Set on tiles the streamer created because a viewpoint asked for them.
		// Runtime-only, and never serialized: it is what keeps a streamed window
		// out of the saved scene, and out of a play session's cloned scene.
		bool bStreamed = false;

		TerrainComponent() = default;

		void serialize(JsonWriter& w) const {
			writeAssetPath<Texture2D>(w, "heightMap", heightMapHandle);

			w.set("tileX", tileCoord.x);
			w.set("tileZ", tileCoord.y);
		}

		void deserialize(const JsonReader& r) {
			heightMapHandle = readAssetPath<Texture2D>(r, "heightMap");

			tileCoord.x = r.getInt("tileX", 0);
			tileCoord.y = r.getInt("tileZ", 0);

			bDirty = true;
		}

	};
	VECOMPONENT(TerrainComponent, "Terrain", "Environment")

	// Only marks dirty: the scene's TerrainSystem owns the shared source and LOD
	// parameters, and it may not exist yet (or may load after this tile). The
	// renderer builds lazily once the scene has settled.
	VECOMPONENTINIT(TerrainComponent, {
		reg.get<TerrainComponent>(e).bDirty = true;
	})

	// Simulated by the scene's PhysicsWorld in play mode. Collider sizes are in
	// world units; TransformComponent's scale does not affect physics.
	VESTRUCT(RigidBodyComponent)
	struct RigidBodyComponent {
		// 0=Static 1=Kinematic 2=Dynamic, matching JPH::EMotionType's order.
		VEPROPERTY(RigidBodyComponent, int, bodyType, "Body Type", "type=combo,options=Static|Kinematic|Dynamic")
		int bodyType = 2;

		// 0=Box 1=Sphere 2=Capsule.
		VEPROPERTY(RigidBodyComponent, int, shape, "Shape", "type=combo,options=Box|Sphere|Capsule")
		int shape = 0;

		VEPROPERTY(RigidBodyComponent, glm::vec3, halfExtents, "Half Extents", "type=drag,minValue=0.01,speed=0.01")
		glm::vec3 halfExtents{ 0.5f };

		VEPROPERTY(RigidBodyComponent, float, radius, "Radius", "type=drag,minValue=0.01,speed=0.01")
		float radius = 0.5f;

		// Cylinder half height; the capsule's total height is 2 * (halfHeight + radius).
		VEPROPERTY(RigidBodyComponent, float, halfHeight, "Capsule Half Height", "type=drag,minValue=0.01,speed=0.01")
		float halfHeight = 0.5f;

		VEPROPERTY(RigidBodyComponent, float, mass, "Mass", "type=drag,minValue=0.001,speed=0.01")
		float mass = 1.0f;

		VEPROPERTY(RigidBodyComponent, float, friction, "Friction", "type=drag,minValue=0,maxValue=2,speed=0.01")
		float friction = 0.5f;

		VEPROPERTY(RigidBodyComponent, float, restitution, "Restitution", "type=drag,minValue=0,maxValue=1,speed=0.01")
		float restitution = 0.0f;

		VEPROPERTY(RigidBodyComponent, float, linearDamping, "Linear Damping", "type=drag,minValue=0,speed=0.01")
		float linearDamping = 0.05f;

		VEPROPERTY(RigidBodyComponent, float, angularDamping, "Angular Damping", "type=drag,minValue=0,speed=0.01")
		float angularDamping = 0.05f;

		VEPROPERTY(RigidBodyComponent, float, gravityFactor, "Gravity Factor", "type=drag,minValue=0,maxValue=4,speed=0.01")
		float gravityFactor = 1.0f;

		VEPROPERTY(RigidBodyComponent, bool, lockRotation, "Lock Rotation", "type=bool")
		bool lockRotation = false;

		RigidBodyComponent() = default;

		void serialize(JsonWriter& w) const {
			w.set("bodyType", bodyType);
			w.set("shape", shape);
			w.set("halfExtents", halfExtents);
			w.set("radius", radius);
			w.set("halfHeight", halfHeight);
			w.set("mass", mass);
			w.set("friction", friction);
			w.set("restitution", restitution);
			w.set("linearDamping", linearDamping);
			w.set("angularDamping", angularDamping);
			w.set("gravityFactor", gravityFactor);
			w.set("lockRotation", lockRotation);
		}

		void deserialize(const JsonReader& r) {
			bodyType = r.getInt("bodyType", bodyType);
			shape = r.getInt("shape", shape);
			halfExtents = r.getVec3("halfExtents", halfExtents);
			radius = r.getFloat("radius", radius);
			halfHeight = r.getFloat("halfHeight", halfHeight);
			mass = r.getFloat("mass", mass);
			friction = r.getFloat("friction", friction);
			restitution = r.getFloat("restitution", restitution);
			linearDamping = r.getFloat("linearDamping", linearDamping);
			angularDamping = r.getFloat("angularDamping", angularDamping);
			gravityFactor = r.getFloat("gravityFactor", gravityFactor);
			lockRotation = r.getBool("lockRotation", lockRotation);
		}
	};
	VECOMPONENT(RigidBodyComponent, "Rigid Body", "Physics")

	// One XPBD lattice node. Positions are authoritative world (chart) space, so
	// the solver needs no parent transform every step; the entity's transform is
	// read only to generate the lattice and to notice the author moving it.
	struct SoftBodyNode {
		ve::Vec3 position{ 0.0 };
		ve::Vec3 previous{ 0.0 };
		// Velocity after the last substep. `previous` only spans one substep, so
		// external systems (wheels) must not differentiate the pair themselves.
		ve::Vec3 velocity{ 0.0 };
		float invMass = 0.0f;
		// Per-node contact sphere from the lattice asset; 0 means the component's
		// nodeRadius. Runtime only.
		float radius = 0.0f;
		// Summed external force (N) for the current fixed step. The vehicle system
		// fills it; the solver applies it in every substep so the resulting
		// impulse does not depend on the substep count, then clears it.
		ve::Vec3 externalForce{ 0.0 };

		// Cached contact plane for the current fixed step: the node is outside
		// when dot(contactNormal, position) >= contactLimit. contactLimit is
		// -1e30 when there was no contact. Rebuilt once per step and projected
		// every substep, so the extra substeps cost no Jolt queries.
		ve::Vec3 contactNormal{ 0.0 };
		ve::Vec3::value_type contactLimit = ve::Vec3::value_type(-1e30);

		// Unbroken beams touching this node. At zero the node is a free particle:
		// it is frozen (invMass 0) so a snapped frame does not shed debris that
		// falls away under gravity.
		int intactBeams = 0;

		// Position the lattice was generated at. Deformation is relative to this,
		// so skinning and the per-node rotations keep a bind pose to work from.
		// Runtime only, and it does not move when the body is dragged: a pure
		// translation of the whole lattice has to read as zero deformation.
		ve::Vec3 restPosition{ 0.0 };
	};

	// A distance constraint between two nodes. Plastic yield rewrites restLength;
	// a broken beam stays in the array (beam indices are referenced elsewhere) but
	// the solver and the debug view skip it.
	struct SoftBodyBeam {
		uint32_t a = 0;
		uint32_t b = 0;
		float restLength = 0.0f;
		float lambda = 0.0f;   // XPBD multiplier, reset every substep
		bool broken = false;
		// Copied from the lattice: breaking-force multiplier and part group
		// (0 = unassigned).
		float strengthScale = 1.0f;
		uint16_t group = 0;
		// Peak |lambda|/h^2 (N) over the frame, reset each step; the fracture pass
		// compares it with the component's break force.
		float peakForce = 0.0f;
	};

	// One collision-surface triangle copied from the lattice asset. The vertices
	// are node indices, so the surface deforms with the lattice and a car-car
	// contact tests a sphere against it.
	struct SoftBodyTriangle {
		uint32_t a = 0;
		uint32_t b = 0;
		uint32_t c = 0;
		uint16_t group = 0;
	};

	// One strut wheel. The four nodes and weights are bound once when the lattice
	// is generated; the wheel itself is a dynamic rigid body (a cylinder) that the
	// strut holds under those nodes, so it rests on the ground through Jolt while
	// the tyre forces still travel through the lattice. Everything below the
	// binding is per-fixed-step state for VehicleSystem and the renderer.
	struct SoftBodyWheel {
		uint32_t nodes[4] = { 0, 0, 0, 0 };
		float weights[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		bool front = false;
		bool driven = false;

		float compression = 0.0f;
		float steer = 0.0f;
		bool grounded = false;
		ve::Vec3 hub{ 0.0 };
		ve::Vec3 contact{ 0.0 };
		glm::vec3 normal{ 0.0f, 1.0f, 0.0f };
		float normalForce = 0.0f;

		// Set false when fracture leaves the four nodes off the main lattice: the
		// strut stops driving the wheel body and it falls free under Jolt.
		bool attached = true;
		// Opaque handle into the world's wheel bodies; 0 until VehicleSystem has
		// created it, and it never leaves 0 in the editor preview.
		uint64_t bodyHandle = 0;
		// The authored wheel centre in bind world space: the point the mesh models
		// the axle at. VehicleSystem realigns the strut to it and the renderer
		// matches wheel islands against it.
		ve::Vec3 bindCenter{ 0.0 };
		// Live body pose; rotation includes steer and rolling spin.
		ve::Vec3 center{ 0.0 };
		glm::quat rotation{ 1.0f, 0.0f, 0.0f, 0.0f };
		// Accumulated rolling angle (rad) about the axle, integrated from spinRate.
		float spin = 0.0f;
		// Angular velocity about the axle (rad/s). Positive rolls the wheel
		// backwards (the axle is local +X and +Z points behind), so a forward
		// drive torque is negative. Drive/brake torque and the tyre's longitudinal
		// slip reaction act on it; the fixed step is split into substeps because a
		// light wheel on a stiff tyre is much stiffer than 60 Hz.
		float spinRate = 0.0f;
	};

	// Beam-network soft body (BeamNG-style jbeam). The authored fields generate a
	// lattice of nodes and beams; everything marked runtime is rebuilt on the
	// first play-mode step and is never serialized.
	VESTRUCT(SoftBodyComponent)
	struct SoftBodyComponent {
		VEPROPERTY(SoftBodyComponent, glm::vec3, halfExtents, "Half Extents", "type=drag,minValue=0.05,speed=0.01")
		glm::vec3 halfExtents{ 1.0f, 0.5f, 2.0f };

		// Cells per axis; (divisions + 1)^3 nodes.
		VEPROPERTY(SoftBodyComponent, int, divisions, "Divisions", "type=drag,speed=1,minValue=1,maxValue=8")
		int divisions = 2;

		VEPROPERTY(SoftBodyComponent, float, totalMass, "Total Mass", "type=drag,minValue=0.1,speed=1")
		float totalMass = 500.0f;

		// XPBD compliance (m/N). Tiny is stiff; raise it to soften the frame.
		VEPROPERTY(SoftBodyComponent, float, compliance, "Compliance", "type=drag,minValue=0,maxValue=0.001,speed=0.000001,format=%.6f")
		float compliance = 1e-6f;

		// Fraction of node velocity removed per second (Jolt's linear damping).
		VEPROPERTY(SoftBodyComponent, float, damping, "Damping", "type=drag,minValue=0,maxValue=0.99,speed=0.01")
		float damping = 0.15f;

		// |strain| past this permanently rewrites the beam's rest length.
		VEPROPERTY(SoftBodyComponent, float, yieldRatio, "Yield Ratio", "type=drag,minValue=0,maxValue=0.5,speed=0.005")
		float yieldRatio = 0.03f;

		// |strain| past this breaks the beam.
		VEPROPERTY(SoftBodyComponent, float, breakRatio, "Break Ratio", "type=drag,minValue=0.01,maxValue=1,speed=0.005")
		float breakRatio = 0.15f;

		// Contact sphere radius per node.
		VEPROPERTY(SoftBodyComponent, float, nodeRadius, "Node Radius", "type=drag,minValue=0.005,maxValue=1,speed=0.005")
		float nodeRadius = 0.08f;

		VEPROPERTY(SoftBodyComponent, bool, debugDraw, "Debug Draw", "type=bool")
		bool debugDraw = true;

		// --- Wheels (raycast suspension) ---
		// Opt-in: a plain soft body keeps P1 behaviour until this is ticked.
		VEPROPERTY(SoftBodyComponent, bool, enableWheels, "Enable Wheels", "type=bool")
		bool enableWheels = false;

		// Four hubs are generated at the bottom corners, inset along X and Z.
		VEPROPERTY(SoftBodyComponent, float, wheelRadius, "Wheel Radius", "type=drag,minValue=0.05,maxValue=1,speed=0.01")
		float wheelRadius = 0.35f;

		VEPROPERTY(SoftBodyComponent, float, wheelInset, "Wheel Inset", "type=drag,minValue=0,maxValue=1,speed=0.01")
		float wheelInset = 0.15f;

		// Hub-to-wheel-centre distance at full extension.
		VEPROPERTY(SoftBodyComponent, float, suspensionRest, "Suspension Rest", "type=drag,minValue=0.05,maxValue=1,speed=0.01")
		float suspensionRest = 0.3f;

		VEPROPERTY(SoftBodyComponent, float, suspensionStiffness, "Spring Stiffness", "type=drag,minValue=0,speed=100")
		float suspensionStiffness = 12000.0f;

		VEPROPERTY(SoftBodyComponent, float, suspensionDamping, "Spring Damping", "type=drag,minValue=0,speed=50")
		float suspensionDamping = 1500.0f;

		VEPROPERTY(SoftBodyComponent, float, tireFriction, "Tire Friction", "type=drag,minValue=0,maxValue=2,speed=0.01")
		float tireFriction = 1.0f;

		// Total wheel torque at the driven wheels, and across all four brakes.
		VEPROPERTY(SoftBodyComponent, float, driveTorque, "Drive Torque", "type=drag,minValue=0,speed=10")
		float driveTorque = 900.0f;

		VEPROPERTY(SoftBodyComponent, float, brakeTorque, "Brake Torque", "type=drag,minValue=0,speed=10")
		float brakeTorque = 3000.0f;

		VEPROPERTY(SoftBodyComponent, float, maxSteerAngle, "Max Steer (deg)", "type=drag,minValue=0,maxValue=60,speed=0.5")
		float maxSteerAngle = 32.0f;

		VEPROPERTY(SoftBodyComponent, int, driveLayout, "Drive Layout", "type=combo,options=RWD|FWD|AWD")
		int driveLayout = 0;

		// Retired with the capsule contacts: nodeRadius is the sphere radius now.
		// Kept as a member (and serialized) so existing scenes and modules keep
		// their layout; it is no longer shown or read.
		float collisionRadius = 0.15f;

		// Retired with the impact-impulse fracture: breaking is strain-based
		// (breakRatio). Kept for layout and scene compatibility.
		float impactToughness = 50.0f;

		// --- Runtime ---
		std::vector<SoftBodyNode> nodes;
		std::vector<SoftBodyBeam> beams;
		// Beam indices, shuffled per substep so Gauss-Seidel has no directional bias.
		std::vector<uint32_t> solveOrder;
		uint32_t rngState = 0x9E3779B9u;
		// Transform position the lattice was generated at, and the centroid last
		// written back; a difference means the author moved the entity.
		ve::Vec3 anchor{ 0.0 };
		ve::Vec3 renderedCenter{ 0.0 };
		bool initialized = false;

		std::vector<SoftBodyWheel> wheels;
		// Lattice nodes defining the chassis frame (centre, +X face, +Y face,
		// -Z face). The solver derives the live orientation from these and writes
		// it into the transform, so the frame deforms with the car.
		uint32_t frameNodes[4] = { 0, 0, 0, 0 };
		glm::vec3 frameForward{ 0.0f, 0.0f, -1.0f };
		glm::vec3 frameUp{ 0.0f, 1.0f, 0.0f };
		// Driver inputs written by the gameplay module: throttle -1..1, brake 0..1,
		// steer -1..1 (positive = right).
		float throttle = 0.0f;
		float brake = 0.0f;
		float steer = 0.0f;

		// Appended last on purpose: a separately-built game module addresses
		// throttle/brake/steer by offset, so new members must not shift the ones
		// above. Identity of the lattice that is currently built (authored shape,
		// flags and scale; not the pose, since the solver writes rotation back). A
		// mismatch means the node/beam array no longer fits and must be rebuilt.
		// previewStamp is the pose-inclusive key the editor preview last built at;
		// a drag rebuilds. appliedMass is the totalMass the inverse masses were
		// last derived from: a difference rescales them in place.
		uint64_t builtTopologyKey = 0;
		uint64_t previewStamp = 0;
		float appliedMass = 0.0f;

		// Bind pose the lattice was generated at: the transform that maps the
		// visual mesh's local space into world space at rest. The renderer's
		// skinning reads it to place vertices; it is never re-authored mid-play.
		ve::Vec3 bindPosition{ 0.0 };
		glm::quat bindRotation{ 1.0f, 0.0f, 0.0f, 0.0f };
		glm::vec3 bindScale{ 1.0f };
		// Set once the solver has stepped this body. The editor's rest-pose
		// preview builds nodes but never steps, so the renderer can tell "show
		// the static mesh" from "take the mesh over and skin it".
		bool simulated = false;

		// Optional baked lattice. When it resolves, its nodes/beams/frame/wheel
		// anchors replace the procedural box entirely and halfExtents/divisions/
		// wheelInset become generation parameters only; when it is empty or fails
		// to load the box is built from them as before. Appended last so a
		// separately-compiled module's offsets above do not move.
		VEPROPERTY(SoftBodyComponent, AssetHandle, collisionAsset, "Collision Lattice", "type=softbody")
		AssetHandle collisionAsset;

		// Submesh-name keywords (comma separated, matched case-insensitively
		// against the submesh name). Matching submeshes are drawn as rigid parts:
		// their vertices follow the lattice as one rigid body and are no longer
		// skinned or uploaded every frame. Keep the keywords on whole objects --
		// matching one material submesh of an object leaves it tearing away from
		// the skinned submeshes around it. Empty skins everything. Appended last
		// for the same reason as collisionAsset above.
		VEPROPERTY(SoftBodyComponent, std::string, rigidSubmeshKeywords, "Rigid Parts", "type=input")
		std::string rigidSubmeshKeywords = "wheel,caliper,disc_,engine,exhaust,mirror";

		// Collision surface copied from the lattice asset. Appended last for the
		// same offset reason as the members above.
		std::vector<SoftBodyTriangle> triangles;

		// Per-beam breaking force, normalized by node mass (N/kg): a beam snaps
		// when its XPBD force exceeds this times the mass of one node, so a sparse
		// and a dense lattice of the same car agree. 5000 N/kg is roughly a 20 m/s
		// separation rate at the 1/480 s substep. 0 disables force breaking and
		// leaves only breakRatio.
		VEPROPERTY(SoftBodyComponent, float, breakForce, "Break Force (N/kg)", "type=drag,minValue=0,speed=100")
		float breakForce = 5000.0f;

		// Per-part break threshold (N) copied from the lattice asset, index = group;
		// 0 or missing derives one from breakForce and the group's beam count.
		// Runtime only. Appended last for the offset reason above.
		std::vector<float> groupStrength;

		// Tyre width (m) and per-wheel mass (kg). Appended after every runtime
		// member so a module built against the previous layout keeps its offsets.
		VEPROPERTY(SoftBodyComponent, float, wheelWidth, "Wheel Width", "type=drag,minValue=0.05,maxValue=1,speed=0.01")
		float wheelWidth = 0.35f;

		VEPROPERTY(SoftBodyComponent, float, wheelMass, "Wheel Mass", "type=drag,minValue=1,speed=1")
		float wheelMass = 24.0f;

		// Fracture topology, recomputed once per step when the broken-beam count
		// changes: a connected-component label per node and the label of the
		// largest live component. The transform follows the main body only, so a
		// detached half no longer drags the whole car's centroid. Runtime only.
		std::vector<uint32_t> componentLabel;
		uint32_t mainComponent = 0xFFFFFFFFu;
		uint32_t brokenBeams = 0;

		SoftBodyComponent() = default;
		SoftBodyComponent(const SoftBodyComponent& other) { copyAuthored(other); }
		SoftBodyComponent& operator=(const SoftBodyComponent& other) {
			if (this != &other)
				copyAuthored(other);
			return *this;
		}
		// Transfer, not copy: the registry swaps components while erasing.
		SoftBodyComponent(SoftBodyComponent&&) = default;
		SoftBodyComponent& operator=(SoftBodyComponent&&) = default;

		void serialize(JsonWriter& w) const {
			w.set("halfExtents", halfExtents);
			w.set("divisions", divisions);
			w.set("totalMass", totalMass);
			w.set("compliance", compliance);
			w.set("damping", damping);
			w.set("yieldRatio", yieldRatio);
			w.set("breakRatio", breakRatio);
			w.set("nodeRadius", nodeRadius);
			w.set("debugDraw", debugDraw);
			w.set("enableWheels", enableWheels);
			w.set("wheelRadius", wheelRadius);
			w.set("wheelInset", wheelInset);
			w.set("suspensionRest", suspensionRest);
			w.set("suspensionStiffness", suspensionStiffness);
			w.set("suspensionDamping", suspensionDamping);
			w.set("tireFriction", tireFriction);
			w.set("driveTorque", driveTorque);
			w.set("brakeTorque", brakeTorque);
			w.set("maxSteerAngle", maxSteerAngle);
			w.set("driveLayout", driveLayout);
			w.set("wheelWidth", wheelWidth);
			w.set("wheelMass", wheelMass);
			w.set("collisionRadius", collisionRadius);
			w.set("impactToughness", impactToughness);
			w.set("breakForce", breakForce);
			writeAssetPath<SoftBodyCollisionAsset>(w, "collisionAsset", collisionAsset);
			w.set("rigidSubmeshKeywords", rigidSubmeshKeywords);
		}

		void deserialize(const JsonReader& r) {
			halfExtents = r.getVec3("halfExtents", halfExtents);
			divisions = r.getInt("divisions", divisions);
			totalMass = r.getFloat("totalMass", totalMass);
			compliance = r.getFloat("compliance", compliance);
			damping = r.getFloat("damping", damping);
			yieldRatio = r.getFloat("yieldRatio", yieldRatio);
			breakRatio = r.getFloat("breakRatio", breakRatio);
			nodeRadius = r.getFloat("nodeRadius", nodeRadius);
			debugDraw = r.getBool("debugDraw", debugDraw);
			enableWheels = r.getBool("enableWheels", enableWheels);
			wheelRadius = r.getFloat("wheelRadius", wheelRadius);
			wheelInset = r.getFloat("wheelInset", wheelInset);
			suspensionRest = r.getFloat("suspensionRest", suspensionRest);
			suspensionStiffness = r.getFloat("suspensionStiffness", suspensionStiffness);
			suspensionDamping = r.getFloat("suspensionDamping", suspensionDamping);
			tireFriction = r.getFloat("tireFriction", tireFriction);
			driveTorque = r.getFloat("driveTorque", driveTorque);
			brakeTorque = r.getFloat("brakeTorque", brakeTorque);
			maxSteerAngle = r.getFloat("maxSteerAngle", maxSteerAngle);
			driveLayout = r.getInt("driveLayout", driveLayout);
			wheelWidth = r.getFloat("wheelWidth", wheelWidth);
			wheelMass = r.getFloat("wheelMass", wheelMass);
			collisionRadius = r.getFloat("collisionRadius", collisionRadius);
			impactToughness = r.getFloat("impactToughness", impactToughness);
			breakForce = r.getFloat("breakForce", breakForce);
			collisionAsset = readAssetPath<SoftBodyCollisionAsset>(r, "collisionAsset");
			rigidSubmeshKeywords = r.getString("rigidSubmeshKeywords", rigidSubmeshKeywords);
			resetRuntime();
		}

	private:
		void copyAuthored(const SoftBodyComponent& other) {
			halfExtents = other.halfExtents;
			divisions = other.divisions;
			totalMass = other.totalMass;
			compliance = other.compliance;
			damping = other.damping;
			yieldRatio = other.yieldRatio;
			breakRatio = other.breakRatio;
			nodeRadius = other.nodeRadius;
			debugDraw = other.debugDraw;
			enableWheels = other.enableWheels;
			wheelRadius = other.wheelRadius;
			wheelInset = other.wheelInset;
			suspensionRest = other.suspensionRest;
			suspensionStiffness = other.suspensionStiffness;
			suspensionDamping = other.suspensionDamping;
			tireFriction = other.tireFriction;
			driveTorque = other.driveTorque;
			brakeTorque = other.brakeTorque;
			maxSteerAngle = other.maxSteerAngle;
			driveLayout = other.driveLayout;
			wheelWidth = other.wheelWidth;
			wheelMass = other.wheelMass;
			collisionRadius = other.collisionRadius;
			impactToughness = other.impactToughness;
			breakForce = other.breakForce;
			collisionAsset = other.collisionAsset;
			rigidSubmeshKeywords = other.rigidSubmeshKeywords;
			resetRuntime();
		}

		void resetRuntime() {
			nodes.clear();
			beams.clear();
			solveOrder.clear();
			triangles.clear();
			groupStrength.clear();
			componentLabel.clear();
			mainComponent = 0xFFFFFFFFu;
			brokenBeams = 0;
			wheels.clear();
			rngState = 0x9E3779B9u;
			anchor = ve::Vec3(0.0);
			renderedCenter = ve::Vec3(0.0);
			initialized = false;
			builtTopologyKey = 0;
			previewStamp = 0;
			appliedMass = 0.0f;
			frameNodes[0] = frameNodes[1] = frameNodes[2] = frameNodes[3] = 0;
			frameForward = glm::vec3(0.0f, 0.0f, -1.0f);
			frameUp = glm::vec3(0.0f, 1.0f, 0.0f);
			throttle = 0.0f;
			brake = 0.0f;
			steer = 0.0f;
			bindPosition = ve::Vec3(0.0);
			bindRotation = glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
			bindScale = glm::vec3(1.0f);
			simulated = false;
		}
	};
	VECOMPONENT(SoftBodyComponent, "Soft Body", "Physics")


}