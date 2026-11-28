#pragma once

#include "Core/Core.h"
#include "Scene/Scene.h"
#include "RenderContext.h"
#include "Renderer/SoftBodySkin.h"

#include <unordered_map>

// Translates ECS scene data into GPU-ready draw commands.
// Traverses the Scene's entity registry to collect visible meshes, lights,
// and their material bindings into a RenderContext consumed by RenderPipeline.
//
// Responsibilities:
// - Per-draw bounds (the passes cull with them, each against its own view)
// - Screen-space LOD selection
// - Material override resolution per submesh
// - Light collection and attenuation setup
//
// Does NOT own scene data, submit commands to the GPU, or manage
// render passes. Scene is read-only during traversal.

namespace ve {

	class VE_API SceneRenderer {
	public:
		SceneRenderer(const Ref<Scene>& scene);

		// Skins the visual mesh of every simulated soft body and emits its draw
		// commands. Must run before collectAllMesh, which skips the entities this
		// one takes over.
		void collectSoftBodyMeshes(RenderContext& ctx);
		void collectAllMesh(RenderContext& ctx);
		// Water sheets: a generated grid plus a per-entity wave material, emitted on
		// their own layer so the opaque pass leaves them to the transparent one.
		void collectWater(RenderContext& ctx);
		void collectAllLight(RenderContext& ctx);
		void collectAllSprites(RenderContext& ctx);
		void collectAllParticles(RenderContext& ctx);
		void collectSoftBodyDebug(RenderContext& ctx);

	private:
		SoftBodySkin m_softBodySkin;

		// Sticky per-entity LOD so a mesh sitting on a switch boundary does not flip
		// level every frame. Pruned by age when it grows past a few thousand entries.
		struct LodState {
			int      lod   = 0;
			uint32_t frame = 0;
		};
		std::unordered_map<uint32_t, LodState> m_lodState;

		// Coarsest level of `mesh` whose screen-space error fits `errorPixels`, with
		// hysteresis against the entity's last choice.
		int selectLod(uint32_t entityId, const StaticMesh& mesh,
		              const glm::vec3& boundsCenter, const glm::vec3& boundsExtent,
		              float pixelsPerRadian, float lodBias, uint32_t frame);

		Ref<Scene> m_scene;
	};

}