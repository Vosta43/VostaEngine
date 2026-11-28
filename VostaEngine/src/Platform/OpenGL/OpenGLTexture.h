#pragma once

#include "Core/Core.h"
#include "Renderer/Texture.h"
#include "Asset/TextureResource.h"

namespace ve {
	class OpenGLTexture2D : public Texture2D {
	public:
		OpenGLTexture2D(const std::string& path); // Be ready to deprecated
		OpenGLTexture2D(uint32_t width, uint32_t height);
		OpenGLTexture2D(Ref<TextureResource> textureResource);
		OpenGLTexture2D(uint32_t rendererID, uint32_t width, uint32_t height, bool ownsTexture);
		// Non-owning wrapper that also records the storage format, so getFormat()
		// (readback, memory accounting) matches what the owner allocated.
		OpenGLTexture2D(uint32_t rendererID, uint32_t width, uint32_t height, TextureFormat format,
			bool ownsTexture = false);
		// Creates an empty 2D texture with the given format (e.g. TextureFormat::RG16F).
		OpenGLTexture2D(uint32_t width, uint32_t height, TextureFormat format);
		// Same, with a mip chain of `mipLevels` levels. Every level is uploaded by the
		// caller (setData / setDataLevel); nothing generates them.
		OpenGLTexture2D(uint32_t width, uint32_t height, TextureFormat format, uint32_t mipLevels);
		// Empty texture with explicit sampling state; sampler.mipmaps allocates the
		// full chain (call genMipmaps() after uploading level 0).
		OpenGLTexture2D(uint32_t width, uint32_t height, TextureFormat format,
			const SamplerDesc& sampler);
		OpenGLTexture2D(uint32_t width, uint32_t height, TextureFormat format,
			uint32_t mipLevels, const SamplerDesc& sampler);
		~OpenGLTexture2D();

		void genMipmaps() override;

		uint32_t getWidth() const override {return m_width;}
		uint32_t getHeight() const override { return m_height; }

		const std::string& getTextureFilePath() const override {return m_path;}

		void setData(void* data,uint32_t size) override;
		void setSubData(const void* data, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
			int32_t rowPitchTexels = 0) override;
		void setDataLevel(void* data, uint32_t size, uint32_t mip) override;

		void bind(uint32_t slot = 0) const override;
		void bindImage(uint32_t unit, ImageAccess access, int level = 0,
			bool layered = false, int layer = 0) const override;
		void unbindImage(uint32_t unit) const override;
		uint32_t getRendererID() const override { return m_rendererId; }
		TextureFormat getFormat() const override { return m_format; }
	private:
		uint32_t m_width;
		uint32_t m_height;

		bool m_ownsTexture;

		std::string m_path;
		uint32_t m_rendererId;
		// Format the texture was created with; setData() uses it to pick the
		// correct data format / component type instead of assuming RGBA8.
		TextureFormat m_format;
	};


	class OpenGLTextureCube : public TextureCubeMap {
	public:
		// Use normal texture 2d to create texture cube map
		OpenGLTextureCube(Ref<TextureCubeMapResource> textureResource);
		// Creates an empty RGBA16F cubemap with the given face size, suitable as a render target.
		OpenGLTextureCube(uint32_t faceSize);
		// Creates an empty RGBA16F cubemap with the given face size and mip level count.
		OpenGLTextureCube(uint32_t faceSize, uint32_t mipLevels);
		~OpenGLTextureCube();

		uint32_t getWidth() const override { return m_width; }
		uint32_t getHeight() const override { return m_height; }

		const std::string& getTextureFilePath() const override { return m_path; }
		void setData(void* data, uint32_t size) override;

		void bind(uint32_t slot = 0) const override;
		void bindImage(uint32_t unit, ImageAccess access, int level = 0,
			bool layered = false, int layer = 0) const override;
		void unbindImage(uint32_t unit) const override;
		uint32_t getRendererID() const override { return m_rendererId; }
		TextureFormat getFormat() const override { return m_format; }
	private:
		uint32_t m_width;
		uint32_t m_height;

		std::string m_path;
		uint32_t m_rendererId;
		TextureFormat m_format;
	};


	class OpenGLTexture2DArray : public Texture2DArray {
	public:
		// Uploads `data` (width*height*layers values, slice-major) into a new
		// GL_TEXTURE_2D_ARRAY. Linear filter, clamp-to-edge, no mipmaps — the weight
		// map it backs is sampled 1:1 against the tile.
		OpenGLTexture2DArray(uint32_t width, uint32_t height, uint32_t layers,
			TextureFormat format, const void* data);
		OpenGLTexture2DArray(uint32_t width, uint32_t height, uint32_t layers,
			TextureFormat format, const void* data, const SamplerDesc& sampler);
		~OpenGLTexture2DArray();

		void genMipmaps() override;

		uint32_t getWidth() const override { return m_width; }
		uint32_t getHeight() const override { return m_height; }
		uint32_t getLayers() const override { return m_layers; }

		const std::string& getTextureFilePath() const override { return m_path; }
		void setData(void* data, uint32_t size) override;
		void setDataLevel(void* data, uint32_t size, uint32_t mip) override;
		void setDataLayer(const void* data, uint32_t size, uint32_t layer,
			uint32_t mip = 0) override;

		void bind(uint32_t slot = 0) const override;
		void bindImage(uint32_t unit, ImageAccess access, int level = 0,
			bool layered = false, int layer = 0) const override;
		void unbindImage(uint32_t unit) const override;
		uint32_t getRendererID() const override { return m_rendererId; }
		TextureFormat getFormat() const override { return m_format; }
	private:
		uint32_t m_width;
		uint32_t m_height;
		uint32_t m_layers;
		std::string m_path;
		uint32_t m_rendererId;
		TextureFormat m_format;
	};


	class OpenGLTexture3D : public Texture3D {
	public:
		// Uploads `data` (width*height*depth floats) as a single-channel R16F
		// 3D texture. Linear filter, repeat wrap on all axes, no mipmaps.
		OpenGLTexture3D(uint32_t width, uint32_t height, uint32_t depth, const float* data);
		// Uploads `data` as a 3D texture in the given float format (e.g. RGBA16F
		// for precomputed scattering LUTs). Linear filter, no mipmaps. Wrap mode
		// is clamp-to-edge by default (keeps boundary texels from being blurred
		// during LUT lookups) or repeat (periodic noise volumes) when repeatWrap.
		OpenGLTexture3D(uint32_t width, uint32_t height, uint32_t depth, TextureFormat format, const float* data, bool repeatWrap = false);
		~OpenGLTexture3D();

		uint32_t getWidth() const override { return m_width; }
		uint32_t getHeight() const override { return m_height; }
		uint32_t getDepth() const override { return m_depth; }

		const std::string& getTextureFilePath() const override { return m_path; }
		void setData(void* data, uint32_t size) override;

		void bind(uint32_t slot = 0) const override;
		void bindImage(uint32_t unit, ImageAccess access, int level = 0,
			bool layered = false, int layer = 0) const override;
		void unbindImage(uint32_t unit) const override;
		uint32_t getRendererID() const override { return m_rendererId; }
		TextureFormat getFormat() const override { return m_format; }
	private:
		uint32_t m_width;
		uint32_t m_height;
		uint32_t m_depth;

		std::string m_path;
		uint32_t m_rendererId;
		// Format the texture was created with; setData() uses it to pick the
		// correct data format / component type instead of assuming R16F.
		TextureFormat m_format;
		bool m_repeatWrap;
	};

}
