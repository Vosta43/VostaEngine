#pragma once

#include "Core/Core.h"
#include "Renderer/RenderContext.h"
#include "Renderer/StaticMesh.h"
#include "Asset/StaticMeshResource.h"

#include <gtc/quaternion.hpp>
#include <array>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace ve {

	class EntityRegistry;
	struct SoftBodyComponent;
	struct StaticMeshComponent;

	// CPU linear-blend skinning for soft bodies that also carry a
	// StaticMeshComponent. The visual mesh is split in two: submeshes whose names
	// match the component's rigid keywords become rigid parts (each follows the
	// lattice as one rigid body, or rides its wheel when it sits on the axle;
	// drawn from a static buffer that is never rewritten), the rest is bound to
	// the four nearest lattice nodes and re-skinned every frame.
	//
	// Every body owns cloned GPU meshes: ResourceManager shares meshes by handle,
	// so two cars drawing the shared instance would overwrite each other's
	// vertices.
	class VE_API SoftBodySkin {
	public:
		// Builds/refreshes the skinned mesh of every simulated body and appends
		// its draw commands. Bodies it draws are reported by owns(); the generic
		// mesh collector has to skip those or the rest mesh draws on top.
		void collect(EntityRegistry& registry, RenderContext& ctx);

		bool owns(uint32_t entityId) const;

	private:
		// Vertex -> nearest four lattice nodes, solved in the mesh's local space so
		// the result depends only on (mesh, lattice), never on where the body sits.
		// Shared: every world drawing the same pair reuses one solve.
		struct Binding {
			std::vector<std::array<uint32_t, 4>> nodes;
			std::vector<std::array<float, 4>> weights;
		};

		// One rigid island: submeshes of one object that move together. Vertices
		// are baked in the part's pivot space, so drawing it only needs a
		// rotation and a world pivot.
		struct RigidPart {
			// (slot in the rigid GPU mesh, submesh index in the source mesh)
			std::vector<std::pair<uint32_t, uint32_t>> submeshes;
			glm::dvec3 pivot{ 0.0 };
			std::array<uint32_t, 4> nodes{};
			std::array<float, 4> weights{};
			// Furthest baked vertex from the pivot, for the draw bounds.
			float radius = 0.0f;

			// Index of the soft body wheel this island rides on, or -1 when it is
			// lattice-driven. The draw rotates the island about its wheel's measured
			// axle, so every coaxial piece turns as one assembly.
			int wheel = -1;
		};

		// The centre the wheel meshes of one wheel turn about, baked against the
		// bind pose: the middle of the largest island matched to that wheel.
		struct WheelAnchor {
			glm::dvec3 center{ 0.0 };
			float radius = 0.0f;
			bool valid = false;
		};

		// Baked skin inputs of one vertex: the bind offset from each influencing
		// node, already weight-scaled, plus the bind-rotated normal and tangent.
		struct SkinVertex {
			std::array<uint32_t, 4> nodes{};
			std::array<glm::vec3, 4> offset{};
			std::array<float, 4> weights{};
			glm::vec3 normal{ 0.0f };
			glm::vec3 tangent{ 0.0f };
		};

		struct Body {
			AssetHandle meshHandle;
			uint64_t topologyKey = 0;
			size_t nodeCount = 0;
			// Bind pose the entry was baked against. topologyKey folds out the
			// pose, so a re-initialise elsewhere has to be caught here or the
			// skin keeps offsets from the old rest.
			glm::dvec3 bindPosition{ 0.0 };
			glm::quat bindRotation{ 1.0f, 0.0f, 0.0f, 0.0f };
			glm::vec3 bindScale{ 1.0f };
			// Keyword list the split was built with; editing it rebuilds.
			std::string keywords;

			// Rest geometry as authored. Read-only source of names and materials.
			Ref<StaticMeshResource> resource;
			// The skinned subset (the whole mesh when nothing is rigid).
			Ref<StaticMeshResource> flexResource;
			// The rigid subset, vertices baked around each part's pivot. Null when
			// nothing is rigid.
			Ref<StaticMeshResource> rigidResource;
			// Per-body GPU copies. The flex one is rewritten every frame.
			Ref<StaticMesh> gpuFlex;
			Ref<StaticMesh> gpuRigid;

			std::vector<RigidPart> rigidParts;
			// One per soft body wheel; invalid until a wheel island matched.
			std::vector<WheelAnchor> wheelAnchors;
			// flexResource submesh -> source submesh, for material overrides.
			std::vector<uint32_t> flexSourceSubmesh;

			// Working copy rewritten and uploaded every frame.
			std::vector<Vertex> skinned;

			// Shared, read-only K=4 bindings, one row per flex vertex.
			std::shared_ptr<const Binding> binding;
			std::vector<SkinVertex> skinVertices;

			// Unit direction of every beam in the rest pose, for per-node rotation.
			std::vector<glm::dvec3> beamRestDirections;

			// Per-frame scratch, sized with the lattice.
			std::vector<glm::dmat3> nodeRotations;
			std::vector<glm::mat3> nodeRotationsF;
			std::vector<glm::vec3> nodeOffsetsF;
			std::vector<glm::dvec3> restScratch;
			std::vector<glm::dvec3> currentScratch;
			// Node positions and centroid the current skinned buffer and rotation
			// cache were built from. Skipping the skin is only valid while the
			// lattice stays where it left it.
			std::vector<glm::dvec3> lastSkinNodes;
			bool prepared = false;
			glm::dvec3 lastCentroid{ 0.0 };

			// Frame index before which a failed asset resolve is not retried.
			uint32_t retryFrame = 0;
			bool ready = false;
		};

		// One source mesh taken apart: the skinned subset and the rigid islands.
		// splitDone stays false when no keyword matched, which means "skin the
		// source mesh as-is".
		struct MeshSplit {
			Ref<StaticMeshResource> flex;    // null: every submesh is rigid
			Ref<StaticMeshResource> rigid;   // null: nothing matched
			std::vector<RigidPart> parts;
			std::vector<uint32_t> flexSourceSubmesh;
			bool splitDone = false;
		};

		// Resolves the shared binding, solving it on first use for this pair.
		// `bind` only removes the placement dependence; the solve itself is local.
		static std::shared_ptr<const Binding> bindingFor(
			const std::string& meshPath, uint64_t topologyKey,
			const Ref<StaticMeshResource>& geometry, const SoftBodyComponent& body,
			const glm::dmat4& bind);

		// Classifies submeshes by the keyword list; rigid submeshes are grouped
		// into islands and baked around their pivots, flex submeshes are compacted
		// into their own buffer.
		static MeshSplit splitMesh(const StaticMeshResource& source,
								   const std::string& keywords,
								   const glm::dmat4& bind,
								   const glm::dmat3& bindRotation);
		// Bakes the per-vertex skin inputs from the binding and the bind pose.
		static void buildSkinVertices(Body& entry, const SoftBodyComponent& body,
									  const glm::dmat4& bind);
		// Binds each rigid part's pivot to its four nearest lattice nodes.
		static void bindRigidParts(Body& entry, const SoftBodyComponent& body,
								   const glm::dmat4& bind);

		bool build(Body& entry, const SoftBodyComponent& body,
				   const StaticMeshComponent& meshComp, uint32_t frame);
		void skinAndEmit(Body& entry, const SoftBodyComponent& body,
						 const StaticMeshComponent& meshComp, RenderContext& ctx);

		std::unordered_map<uint32_t, Body> m_bodies;
		// Ids kept this frame; the rest are dropped.
		std::vector<uint32_t> m_seen;
	};

}
