#include "vepch.h"
#include "DebugLinesPass.h"

#include "Renderer/Buffer.h"
#include "Renderer/RenderCommand.h"
#include "Renderer/VertexArray.h"

#include <algorithm>

namespace ve {

	void DebugLinesPass::init() {
		m_vao = VertexArray::create();
		m_capacity = 8192;
		m_vbo = VertexBuffer::create(m_capacity, BufferUsage::Stream);
		m_vbo->setLayout({
			{ ShaderDataType::Float3, "a_Position" },
			{ ShaderDataType::Float3, "a_Color" },
		});
		m_vao->addVertexBuffer(m_vbo);
	}

	void DebugLinesPass::execute(RenderContext& ctx) {
		if (!beginPass(ctx))
			return;

		const bool drawable = !ctx.debugLines.empty() && m_vao && m_vbo && m_shader && m_shader->isValid();
		if (drawable) {
			const uint32_t bytes = static_cast<uint32_t>(
				ctx.debugLines.size() * sizeof(DebugLineVertex));
			if (bytes > m_capacity) {
				m_capacity = std::max(bytes, m_capacity * 2);
				m_vbo->reallocate(m_capacity);
			}
			m_vbo->setSubData(ctx.debugLines.data(), bytes, 0);

			m_shader->bind();
			m_shader->setMat4("u_ViewProj", ctx.projMatrix * ctx.viewMatrix);

			// Core-profile drivers may only accept a 1-pixel line, so no wider than
			// the guaranteed minimum.
			RenderStateDesc state = RenderCommand::currentState();
			state.topology = PrimitiveType::Lines;
			state.depth.test = false;
			state.depth.write = false;
			state.raster.lineWidth = 1.0f;
			RenderCommand::applyPipelineState(state);

			m_vao->bind();
			RenderCommand::drawArrays(static_cast<uint32_t>(ctx.debugLines.size()));
			m_vao->unbind();

			// The backend keeps topology in its cached state, so leaving Lines here
			// would make the next frame's triangle passes draw as lines.
			state.topology = PrimitiveType::Triangles;
			RenderCommand::applyPipelineState(state);

			m_shader->unbind();
		}

		m_boundTarget->unbind();
		if (drawable)
			setWritten(m_boundTarget);
	}

}
