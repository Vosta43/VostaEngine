#pragma once

#include "Core/Core.h"
#include "Core/AssetHandle.h"

#include <glm.hpp>
#include <vector>

namespace ve {

	class Archive;

	struct Vertex {
		glm::vec3 position;
		glm::vec2 uv;
		glm::vec3 normal;
		glm::vec3 tangent;
	};
	// One baked discrete LOD: an index range into the shared index buffer plus the
	// geometric error it introduces, in mesh units. Index ranges reference the
	// original vertex buffer (simplification never rewrites vertices), so every
	// level shares one VBO and every LOD's bounds stay inside LOD0's.
	struct VE_API LodRange {
		uint32_t firstIndex = 0;
		uint32_t indexCount = 0;
		float    errorWorld = 0.0f;   // LOD0 leaves this 0
	};
	//
	struct VE_API SubMeshResource {

		std::string name; //For display
		uint32_t firstIndex;
		uint32_t indexCount; // Continous count. For renderer.
		AssetHandle materialHandle;
		std::string materialPath;

		// Finest first. Empty on meshes that were never baked (built-ins,
		// procedural geometry, assets from before the LOD pass).
		std::vector<LodRange> lods;

	};
	// TODO: Devided into submeshes
	struct VE_API StaticMeshResource {
		std::vector<Vertex> vertexBuffer;
		std::vector<int> indexBuffer;

		std::vector<SubMeshResource> subMeshes;

		// Bulk vertex/index data, so this is written through a binary Archive.
		// Material handles travel as asset paths. Defined in StaticMeshImporter.cpp
		// to keep the ResourceManager dependency out of this header.
		void serialize(Archive& ar) const;
		bool deserialize(Archive& ar);
	};

}
