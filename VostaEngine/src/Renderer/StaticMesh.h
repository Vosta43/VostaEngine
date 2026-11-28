#pragma once

#include "Core/Core.h"
#include "Renderer/Buffer.h"
#include "Renderer/VertexArray.h"
#include "Asset/StaticMeshResource.h"

#include <string>

namespace ve {

	class VE_API StaticMesh {
	public:
		virtual ~StaticMesh() = default;

		static Ref<StaticMesh> create(const std::string& path);
		static Ref<StaticMesh> create(const Ref<StaticMeshResource>& staticMeshResource);
		// `usage` picks the storage hint for the vertex buffer. Dynamic is for a
		// mesh whose vertices are rewritten (skinned soft bodies); the default
		// Static is the write-once case every asset goes through.
		static Ref<StaticMesh> create(const Ref<StaticMeshResource>& staticMeshResource,
									  BufferUsage usage);

		static Ref<StaticMeshResource> load(const std::string& path);
		// Kept as its own exported overload: consumers built before the usage
		// parameter existed import this symbol, so it must not disappear.
		static Ref<StaticMesh> upload(Ref<StaticMeshResource> staticMeshResource);
		static Ref<StaticMesh> upload(Ref<StaticMeshResource> staticMeshResource,
									  BufferUsage usage);
		static Ref<StaticMesh> createPlaceholder();

		virtual void bind() const = 0;
		virtual void unbind() const = 0;

		virtual void draw() const = 0;
		virtual void draw(uint32_t startIndex, uint32_t indexCount) const = 0;

		virtual uint32_t getVertexCount() const = 0;
		virtual uint32_t getIndexCount() const = 0;

		virtual const Ref<VertexArray>& getVertexArray() const = 0;
		virtual const std::vector<SubMeshResource>& getSubmeshes() const = 0;

		virtual glm::vec3 getAabbMin() const = 0;
		virtual glm::vec3 getAabbMax() const = 0;

		// Rewrites the whole vertex buffer. Only valid on a mesh created with a
		// rewritable usage (Dynamic/Stream); the byte count must match the
		// resource it was created from. Declared last so the vtable prefix a
		// separately-compiled consumer sees does not move.
		virtual void updateVertices(const void* data, uint32_t byteSize) = 0;

	private:

	};

}
