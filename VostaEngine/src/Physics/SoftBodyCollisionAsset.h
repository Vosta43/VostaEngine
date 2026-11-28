#pragma once

#include "Core/Core.h"

#include <glm.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace ve {

	// Cells per axis cap. The component's property range agrees; a larger authored
	// value is clamped here so node and beam counts stay bounded.
	inline constexpr int kMaxSoftBodyDivisions = 8;

	// A soft body's collision lattice in local space (the entity's scale and
	// rotation are applied when the solver builds its world nodes). A box is one
	// way to fill this; a baked asset stores whatever was generated, and the
	// solver only walks the arrays, so a hand- or mesh-derived lattice fits the
	// same contract.
	struct VE_API SoftBodyLatticeSpec {
		// Generation parameters, informational once rendered into the arrays.
		glm::vec3 halfExtents{ 1.0f, 0.5f, 2.0f };
		int divisions = 2;
		float wheelInset = 0.15f;

		std::vector<glm::vec3> nodes;

		// Parallel to `nodes`. 0 means "use the component's nodeRadius"; a lattice
		// fitted to a mesh can size individual contact spheres.
		std::vector<float> nodeRadius;
		// Part group per node, 0 = chassis. The fracture pass breaks a group as a
		// unit and the skin binds a part's vertices only to its own group.
		std::vector<uint16_t> nodeGroup;

		struct Beam {
			uint32_t a = 0;
			uint32_t b = 0;
			// Multiplier on the component's break force; seam beams between two
			// parts sit below 1 so a hit tears the seam instead of the part.
			float strengthScale = 1.0f;
			// Attachment set: seams of one part share its group so an overloaded
			// joint lets the part go as a unit. 0 = no group (interior beams).
			uint16_t group = 0;
		};
		std::vector<Beam> beams;

		// Summed force (N) a group breaks at; 0 or past-the-end derives it from
		// the group's beams and their strengthScale.
		std::vector<float> groupStrength;

		// Collision surface in the same node space. Each vertex is a node index,
		// so the surface deforms with the lattice -- which is what a car-car
		// contact tests a node sphere against.
		struct Triangle {
			uint32_t a = 0;
			uint32_t b = 0;
			uint32_t c = 0;
			uint16_t group = 0;
		};
		std::vector<Triangle> triangles;

		// Centre, +X face, +Y face, -Z face: the chassis frame taps these nodes.
		uint32_t frameNodes[4] = { 0, 0, 0, 0 };

		// Bottom-corner wheel hubs (local space) and the four bottom-layer nodes
		// each binds to. The blend weights stay runtime state: they are measured
		// against the world-space hub after the transform is applied.
		struct WheelAnchor {
			glm::vec3 hub{ 0.0f };
			uint32_t nodes[4] = { 0, 0, 0, 0 };
		};
		std::vector<WheelAnchor> wheels;
	};

	// The procedural box: (divisions + 1)^3 nodes, three axis beams plus six face
	// diagonals per cell, the outer cell faces as collision triangles, and the
	// 2x2 bottom-patch wheel anchors. `divisions` is
	// clamped to [1, kMaxSoftBodyDivisions]. Shared by the runtime fallback and
	// the editor's asset generation so both produce the same lattice.
	VE_API SoftBodyLatticeSpec buildBoxLattice(const glm::vec3& halfExtents, int divisions,
											   float wheelInset);

	// ResourceManager wrapper around a baked .veasset collision lattice, so a
	// component can reference it by handle like any other asset.
	struct VE_API SoftBodyCollisionAsset {
		SoftBodyLatticeSpec lattice;
		// Mesh the lattice was fitted to (stored key), used for regeneration and
		// shown in the editor as provenance.
		std::string sourceMesh;
		// Bumped on every in-place refresh so a built lattice notices the edit.
		uint64_t revision = 0;

		static Ref<SoftBodyCollisionAsset> create(const std::string& path);

		// Re-reads a registered asset in place after the editor regenerated it.
		// No-op when the path is not loaded or the file is invalid.
		static void refreshFromFile(const std::string& path);

		static bool saveToAsset(const SoftBodyLatticeSpec& lattice, const std::string& sourceMesh,
								const std::string& filePath);
	};

}
