#pragma once

#include "RenderPassBase.h"

namespace ve {

	class VertexArray;
	class VertexBuffer;

	// Draws RenderContext::debugLines as GL_LINES over the presented image. A
	// development overlay (soft-body wireframe), gated by the "softBodyDebug"
	// condition and depth-test disabled, so it never needs the scene's depth
	// buffer and never occludes itself.
	class DebugLinesPass : public RenderPassBase {
	public:
		void init() override;
		void execute(RenderContext& ctx) override;

	private:
		Ref<VertexArray> m_vao;
		Ref<VertexBuffer> m_vbo;
		uint32_t m_capacity = 0;
	};

}
