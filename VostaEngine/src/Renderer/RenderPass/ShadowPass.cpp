#include "vepch.h"
#include "ShadowPass.h"
#include "Renderer/Culling.h"
#include "Renderer/RenderCommand.h"
#include "Core/ResourceManager.h"
#include "Renderer/StaticMesh.h"

namespace ve {

	void ShadowPass::init() {
	}

	void ShadowPass::execute(RenderContext& ctx) {
		// The cascade matrices are only fit when a sun exists; without them the
		// map is meaningless and downstream lighting ignores it anyway.
		if (ctx.shadowCascadeCount <= 0 || !m_target) {
			return;
		}
		m_cascade = m_def.index;
		if (m_cascade < 0 || m_cascade >= ctx.shadowCascadeCount) {
			return;
		}

		if (!beginPass(ctx)) return;

		if (!m_shader) {
			m_target->unbind();
			return;
		}

		m_shader->bind();
		m_shader->setMat4("u_ShadowVP", ctx.shadowLightVP[m_cascade]);

		// Cull by the cascade's own view: casters behind the camera still matter.
		const Frustum lightFrustum = makeFrustum(ctx.shadowLightVP[m_cascade]);

		for (const auto& cmd : ctx.drawMeshCommands) {
			// A surface that opted out (a water sheet) must not be baked in: the
			// cascade runs before the geometry pass, so there is nothing to test it
			// against later.
			if (!cmd.castsShadow) continue;

			if (ctx.cullEnabled && cmd.boundsValid &&
				!intersects(lightFrustum, cmd.boundsCenter, cmd.boundsExtent))
				continue;

			auto mesh = cmd.transientMesh;
			if (!mesh) mesh = ResourceManager::get<StaticMesh>(cmd.meshHandle);
			if (!mesh) continue;

			// The cascade matrices were fit from the render-space view, so casters
			// must go in render-space too.
			m_shader->setMat4("u_Model", renderModelMatrix(cmd, ctx));
			mesh->bind();
			mesh->draw(cmd.startIndex, cmd.indexCount);
			mesh->unbind();
		}

		m_shader->unbind();
		m_target->unbind();

		setWritten(m_target);
	}

}
