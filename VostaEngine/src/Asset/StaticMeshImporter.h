#pragma once

#include "StaticMeshResource.h"

#include <string>
#include <vector>

namespace ve {

	class VE_API StaticMeshImporter {
	public:

		static Ref<StaticMeshResource> importFromFile(const std::string& filePath);

		// External texture files referenced by a mesh source, as bare filenames.
		// ImportManager copies these next to the baked asset so the mesh stays
		// self-contained. Empty for formats with no external references.
		static std::vector<std::string> referencedTextures(const std::string& filePath);

		// Baked-mesh asset IO (.veasset, binary Archive). saveToAsset is what
		// import writes so later loads skip re-parsing the source .obj.
		static bool saveToAsset(const Ref<StaticMeshResource>& resource, const std::string& filePath);
		static Ref<StaticMeshResource> loadFromAsset(const std::string& filePath);

		// Rebuilds a baked mesh in place: drops the old ladder, welds on
		// (position, uv, normal), re-derives tangents from the UV gradient and
		// bakes a new ladder. Repairs assets written while the weld still hashed
		// tangents -- those have no shared edges, so every edge counts as a locked
		// border and the ladder comes out empty.
		static void rebake(StaticMeshResource& resource);

		// Compacts one LOD level into a standalone mesh asset: only the vertices
		// that level references survive, indices are remapped, sub-mesh names and
		// material paths are kept, and a fresh ladder is baked on the reduced
		// buffer. Soft bodies use it for a deform mesh whose per-frame skinning
		// and upload scale with far fewer vertices than the render mesh.
		static bool bakeDeformMesh(const StaticMeshResource& source, int lodLevel,
								   const std::string& outPath);

	private:

	};
}