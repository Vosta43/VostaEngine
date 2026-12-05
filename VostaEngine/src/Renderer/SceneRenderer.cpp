#include "vepch.h"
#include "SceneRenderer.h"
#include "Scene/Components.h"
#include "Scene/Terrain/Terrain.h"
#include "Scene/Terrain/QuadTreeTerrain.h"
#include "Renderer/WaterMaterial.h"

#include <algorithm>
#include <cmath>

namespace ve {

	namespace {
		// Screen-space error budget: a level is good enough while its geometric
		// error stays under this many pixels.
		constexpr float kLodErrorPixels = 2.0f;
		// A switch must clear this band around the boundary before it happens, so a
		// mesh parked on the boundary does not alternate levels every frame.
		constexpr float kLodHysteresis = 1.25f;
	}

	SceneRenderer::SceneRenderer(const Ref<Scene>& scene)
	{
		m_scene = scene;
	}

	int SceneRenderer::selectLod(uint32_t entityId, const StaticMesh& mesh,
	                             const glm::vec3& boundsCenter, const glm::vec3& boundsExtent,
	                             float pixelsPerRadian, float lodBias, uint32_t frame) {
		const auto& submeshes = mesh.getSubmeshes();

		int levelCount = 0;
		for (const auto& sub : submeshes)
			levelCount = std::max(levelCount, static_cast<int>(sub.lods.size()));
		if (levelCount <= 1 || pixelsPerRadian <= 0.0f)
			return 0;

		// One level per entity, so it has to satisfy the worst sub-mesh at that
		// level. A sub-mesh baked with fewer levels draws its finest range instead.
		std::vector<float> errorWorld(static_cast<size_t>(levelCount), 0.0f);
		for (const auto& sub : submeshes) {
			for (size_t lod = 0; lod < sub.lods.size(); ++lod)
				errorWorld[lod] = std::max(errorWorld[lod], sub.lods[lod].errorWorld);
		}

		// Bounds from LOD0 cover every level (simplification only drops vertices).
		const float dist = glm::length(boundsCenter);
		const float radius = glm::length(boundsExtent);
		const float depth = dist - radius;
		if (depth <= 1e-4f)
			return 0;   // camera inside the bounds

		const float worldToPixels = pixelsPerRadian / depth;
		const float budget = kLodErrorPixels * std::exp2(-lodBias);
		const auto errorPixels = [&](int lod) { return errorWorld[lod] * worldToPixels; };

		int lod = 0;
		for (int i = 1; i < levelCount; ++i) {
			if (errorPixels(i) > budget)
				break;
			lod = i;
		}

		auto it = m_lodState.find(entityId);
		if (it != m_lodState.end() && it->second.lod < levelCount) {
			// Dead band around the budget: go coarser only once the next level is
			// clearly cheaper than the budget, and go finer only once the current one
			// is clearly over it. One threshold for both directions would flap.
			const float coarserBudget = budget / kLodHysteresis;
			const float finerBudget   = budget * kLodHysteresis;
			int current = it->second.lod;
			while (current + 1 < levelCount && errorPixels(current + 1) <= coarserBudget)
				++current;
			while (current > 0 && errorPixels(current) > finerBudget)
				--current;
			lod = current;
		}

		m_lodState[entityId] = LodState{ lod, frame };
		return lod;
	}

	void SceneRenderer::collectAllMesh(RenderContext& ctx){
        // Screen-space error is measured through the non-jittered projection: the
        // TAA subpixel jitter would otherwise make the chosen level flicker.
        const float projY = ctx.projMatrixNoJitter[1][1];
        const float pixelsPerRadian = (projY > 1e-6f && ctx.viewPortHeight > 0)
            ? 0.5f * projY * static_cast<float>(ctx.viewPortHeight)
            : 0.0f;

        auto meshGroup = m_scene->getRegistry().group<TransformComponent, StaticMeshComponent>();///////////////////
        for (auto& et : meshGroup) {
            // A simulated soft body draws its skinned mesh instead (see
            // collectSoftBodyMeshes); drawing the shared rest mesh on top would
            // leave the undeformed shape floating over the deformed one.
            if (m_softBodySkin.owns(et))
                continue;

            auto& transform = m_scene->getComponent<TransformComponent>(et);
            auto& meshComp = m_scene->getComponent<StaticMeshComponent>(et);

            auto mesh = ResourceManager::get<StaticMesh>(meshComp.staticMeshHandle);
            if (!mesh) continue;

            // One frustum test per entity, not per submesh.
            const glm::vec3 localMin = mesh->getAabbMin();
            const glm::vec3 localMax = mesh->getAabbMax();
            const glm::mat4 boundsModel = renderModelMatrix(transform.matrixRS(), transform.position, ctx);
            const glm::mat3 basis = glm::mat3(boundsModel);
            const glm::mat3 absBasis(glm::abs(basis[0]), glm::abs(basis[1]), glm::abs(basis[2]));
            const glm::vec3 boundsCenter = glm::vec3(boundsModel * glm::vec4((localMin + localMax) * 0.5f, 1.0f));
            const glm::vec3 boundsExtent = absBasis * ((localMax - localMin) * 0.5f);
            const bool boundsValid = mesh->getVertexCount() > 0;

            const int lod = selectLod(et, *mesh, boundsCenter, boundsExtent,
                                      pixelsPerRadian, (float)meshComp.lodBias,
                                      ctx.frameIndex);
            if (lod >= 0 && lod < RenderContext::kMeshLodLevels)
                ++ctx.meshLodCounts[lod];

            auto& submeshes = mesh->getSubmeshes();

            if (submeshes.empty()) {
                DrawMeshCommand cmd;
                cmd.transform = transform.matrixRS();
                cmd.worldPosition = transform.position;
                cmd.meshHandle = meshComp.staticMeshHandle;
                cmd.materialHandle = meshComp.materialHandle;
                cmd.renderLayer = (uint32_t)meshComp.renderLayer;
                cmd.lod = (uint32_t)lod;
                cmd.boundsCenter = boundsCenter;
                cmd.boundsExtent = boundsExtent;
                cmd.boundsValid = boundsValid;

                ctx.drawMeshCommands.push_back(cmd);
            }
            else {
                // One submesh one command
                for (size_t i = 0; i < submeshes.size(); i++) {
                    DrawMeshCommand cmd;
                    cmd.transform = transform.matrixRS();
                    cmd.worldPosition = transform.position;
                    cmd.meshHandle = meshComp.staticMeshHandle;
                    cmd.renderLayer = (uint32_t)meshComp.renderLayer;
                    cmd.startIndex = submeshes[i].firstIndex;
                    cmd.indexCount = submeshes[i].indexCount;
                    // The tint shows what was actually indexed, not the requested
                    // level: a sub-mesh baked with a shorter ladder draws its
                    // finest range, and the debug view should say so.
                    cmd.lod = (uint32_t)lod;
                    if (!submeshes[i].lods.empty()) {
                        const size_t level = std::min<size_t>((size_t)lod, submeshes[i].lods.size() - 1);
                        const LodRange& range = submeshes[i].lods[level];
                        cmd.startIndex = range.firstIndex;
                        cmd.indexCount = range.indexCount;
                        cmd.lod = (uint32_t)level;
                    }
                    cmd.boundsCenter = boundsCenter;
                    cmd.boundsExtent = boundsExtent;
                    cmd.boundsValid = boundsValid;

                    //VE_CORE_ERROR_PRINT("Single mesh: startIndex=%u, indexCount=%u ",
                    //    cmd.startIndex, cmd.indexCount);
                    if (i < meshComp.submeshEntries.size()
                        && meshComp.submeshEntries[i].materialHandle.isValid()) {
                        cmd.materialHandle = meshComp.submeshEntries[i].materialHandle;
                    }
                    else {
                        cmd.materialHandle = submeshes[i].materialHandle;
                    }

                    ctx.drawMeshCommands.push_back(cmd);
                }
            }
        }//////////////////////////////////////////////////////////////////////////

        // Drop LOD state for meshes that left the scene; ids are reused, so a stale
        // entry would only mis-latch one frame, but the map should not grow forever.
        if (m_lodState.size() > 8192) {
            for (auto it = m_lodState.begin(); it != m_lodState.end(); ) {
                if (ctx.frameIndex - it->second.frame > 120)
                    it = m_lodState.erase(it);
                else
                    ++it;
            }
        }

        // Terrain meshes. The shared source/material/LOD parameters live on the
        // scene's TerrainSystem, so resolve it once here rather than per tile.
        TerrainSubsystem terrain(*m_scene);
        TerrainSystemComponent* terrainSystem = terrain.system();
        // Land the background builds that finished since last frame first, so a tile
        // whose mesh is ready is drawn this frame rather than the next.
        terrain.pumpBuilds();

        auto terrainGroup = m_scene->getRegistry().group<TransformComponent, TerrainComponent>();
        for (auto& et : terrainGroup) {
            // Lazy build: the system may have been created after this tile, so queue
            // it here once the scene has settled. Cheap when already clean.
            TerrainTile tile(*m_scene, et);
            tile.ensureBuiltAsync();
            if (!terrainSystem) continue;

            // Bake the layer weights before the material instance is refreshed, so a
            // freshly baked map uploads the same frame.
            tile.bakeWeights();

            auto& transform = m_scene->getComponent<TransformComponent>(et);
            auto& terrainComp = m_scene->getComponent<TerrainComponent>(et);

            if (!terrainComp.mesh) continue;

            // The per-instance view wraps the system material and carries this
            // terrain's control map; skip the tile if it could not build.
            const glm::vec2 terrainOrigin((float)transform.position.x, (float)transform.position.z);
            Ref<Material> terrainMaterial = tile.ensureMaterialInstance(terrainOrigin);
            if (!terrainMaterial) continue;

            // This tile's world footprint: origin..origin+tileSize. Unioned into the
            // frame's terrain bounds and tagged per draw, so the RVT bake can skip
            // tiles outside the page it renders.
            const float tileSize = TerrainTile::tileWorldSize(terrainComp, *terrainSystem);
            const glm::vec2 tileMin = terrainOrigin;
            const glm::vec2 tileExtent(tileSize);
            if (tileSize > 0.0f) {
                const glm::vec2 hi = terrainOrigin + tileExtent;
                if (!ctx.hasTerrainBounds) {
                    ctx.terrainMinXZ = terrainOrigin;
                    ctx.terrainSizeXZ = tileExtent;
                    ctx.hasTerrainBounds = true;
                }
                else {
                    const glm::vec2 lo = glm::min(ctx.terrainMinXZ, terrainOrigin);
                    const glm::vec2 mx = glm::max(ctx.terrainMinXZ + ctx.terrainSizeXZ, hi);
                    ctx.terrainMinXZ = lo;
                    ctx.terrainSizeXZ = mx - lo;
                }
            }

            // Upload any brush edits accumulated since the last frame.
            tile.flushWeightMap();

            if (terrainComp.quadtree) {
                // Quadtree LOD: draw only the active chunks picked for this camera.
                const auto& actives = terrainComp.quadtree->update(
                    ctx.cameraPosition, terrainSystem->maxDepth,
                    terrainSystem->lodDetail, terrainSystem->renderDistance);
                for (const auto& chunk : actives) {
                    DrawMeshCommand cmd;
                    cmd.transform = transform.matrixRS();
                    cmd.worldPosition = transform.position;
                    cmd.transientMesh = terrainComp.mesh;
                    cmd.transientMaterial = terrainMaterial;
                    cmd.startIndex = chunk.firstIndex;
                    cmd.indexCount = chunk.indexCount;
                    cmd.isTerrain = true;
                    cmd.terrainMinXZ = tileMin;
                    cmd.terrainSizeXZ = tileExtent;
                    ctx.drawMeshCommands.push_back(cmd);
                }
            }
            else {
                // No quadtree built yet: draw the whole mesh (pre-LOD behavior).
                DrawMeshCommand cmd;
                cmd.transform = transform.matrixRS();
                cmd.worldPosition = transform.position;
                cmd.transientMesh = terrainComp.mesh;
                cmd.transientMaterial = terrainMaterial;
                cmd.isTerrain = true;
                cmd.terrainMinXZ = tileMin;
                cmd.terrainSizeXZ = tileExtent;
                ctx.drawMeshCommands.push_back(cmd);
            }
        }
	}

	namespace {
		// Unit water grid: x/z in [-0.5, 0.5], +Y normal, +X tangent. Kept unit so a
		// size change becomes a uniform instead of a mesh rebuild, and so the
		// vertex-stage displacement stays in metres regardless of it.
		Ref<StaticMesh> buildWaterGrid(int subdivisions) {
			const int cells = std::clamp(subdivisions, 2, 512);
			auto resource = CreateRef<StaticMeshResource>();

			const int rowStride = cells + 1;
			resource->vertexBuffer.reserve((size_t)rowStride * (size_t)rowStride);
			resource->indexBuffer.reserve((size_t)cells * (size_t)cells * 6u);

			for (int z = 0; z <= cells; ++z) {
				for (int x = 0; x <= cells; ++x) {
					const float u = (float)x / (float)cells;
					const float v = (float)z / (float)cells;

					Vertex vert{};
					vert.position = glm::vec3(u - 0.5f, 0.0f, v - 0.5f);
					vert.normal = glm::vec3(0.0f, 1.0f, 0.0f);
					vert.tangent = glm::vec3(1.0f, 0.0f, 0.0f);
					vert.uv = glm::vec2(u, v);
					resource->vertexBuffer.push_back(vert);
				}
			}

			for (int z = 0; z < cells; ++z) {
				for (int x = 0; x < cells; ++x) {
					const uint32_t a = (uint32_t)(z * rowStride + x);
					const uint32_t b = a + 1;
					const uint32_t c = a + (uint32_t)rowStride;
					const uint32_t d = c + 1;
					// Wound so cross(edge1, edge2) points +Y, the surface normal.
					resource->indexBuffer.insert(resource->indexBuffer.end(),
					                             { (int)a, (int)c, (int)b, (int)c, (int)d, (int)b });
				}
			}

			return StaticMesh::create(resource);
		}
	} // namespace

	void SceneRenderer::collectWater(RenderContext& ctx) {
		auto waterGroup = m_scene->getRegistry().group<TransformComponent, WaterComponent>();
		for (auto& et : waterGroup) {
			auto& transform = m_scene->getComponent<TransformComponent>(et);
			auto& comp = m_scene->getComponent<WaterComponent>(et);

			if (!comp.mesh || comp.builtSubdivisions != comp.subdivisions) {
				comp.mesh = buildWaterGrid(comp.subdivisions);
				comp.builtSubdivisions = comp.subdivisions;
				if (!comp.mesh) continue;
			}
			// One material per draw, holding this frame's uniforms. Reusing a cached
			// one would let two entities that share it overwrite each other; the
			// derivation below is only a few dozen floats.
			auto material = CreateRef<WaterMaterial>();
			material->setWaves(buildWaterWaves(comp.waveLength, comp.amplitude,
			                                   comp.steepness, comp.waveCount,
			                                   comp.windDirection, comp.windSpeed));
			material->setSurface(comp.size, comp.shallowColor, comp.deepColor,
			                     comp.clarity, comp.depthFade, comp.baseOpacity);

			DrawMeshCommand cmd;
			cmd.transform = transform.matrixRS();
			cmd.worldPosition = transform.position;
			cmd.transientMesh = comp.mesh;
			cmd.transientMaterial = material;
			cmd.renderLayer = RenderLayer::Water;
			cmd.castsShadow = false;

			// Local space is metres (the grid is unit and the shader applies the
			// size), so the half extents are the sheet plus room for the tallest
			// possible crest sum.
			const glm::mat4 boundsModel = renderModelMatrix(cmd, ctx);
			const glm::mat3 basis = glm::mat3(boundsModel);
			const glm::mat3 absBasis(glm::abs(basis[0]), glm::abs(basis[1]), glm::abs(basis[2]));
			const glm::vec3 halfExtents(comp.size.x * 0.5f,
			                            std::max(comp.amplitude, 0.0f) * (float)std::max(comp.waveCount, 1),
			                            comp.size.y * 0.5f);

			cmd.boundsCenter = glm::vec3(boundsModel * glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));
			cmd.boundsExtent = absBasis * halfExtents;
			cmd.boundsValid = true;

			ctx.drawMeshCommands.push_back(cmd);
		}
	}

    void SceneRenderer::collectAllLight(RenderContext& ctx){

        auto lightView = m_scene->getRegistry().group<TransformComponent, LightComponent>();
        for (auto& et : lightView) {
            auto& transform = m_scene->getComponent<TransformComponent>(et);
            auto& lightComp = m_scene->getComponent<LightComponent>(et);
            DrawLightCommand cmd;
            // The transform places the light; the component's own `position` is
            // an offset from it. That field is serialized and drawn in the
            // inspector, but nothing ever read it, so setting it did nothing at
            // all while the light stayed where the entity was.
            cmd.position = ve::Vec3f(transform.position) + lightComp.light.position;
            cmd.light = lightComp.light;
            ctx.drawLightCommands.push_back(cmd);
        }
    }
    void SceneRenderer::collectAllSprites(RenderContext& ctx) {
        auto spriteGroup = m_scene->getRegistry().group<TransformComponent, SpriteRendererComponent>();
        for (auto& et : spriteGroup) {
            auto& transform = m_scene->getComponent<TransformComponent>(et);
            auto& sprite = m_scene->getComponent<SpriteRendererComponent>(et);
            DrawSpriteCommand cmd;
            cmd.transform = transform.matrixRS();
            cmd.worldPosition = transform.position;
            cmd.size = sprite.size;
            cmd.textureHandle = sprite.textureHandle;
            cmd.renderLayer = (uint32_t)sprite.renderLayer;
            ctx.drawSpriteCommands.push_back(cmd);
        }
    }
    void SceneRenderer::collectSoftBodyMeshes(RenderContext& ctx) {
        m_softBodySkin.collect(m_scene->getRegistry(), ctx);
    }
    void SceneRenderer::collectSoftBodyDebug(RenderContext& ctx) {
        for (uint32_t et : m_scene->getRegistry().group<TransformComponent, SoftBodyComponent>()) {
            const SoftBodyComponent& body = m_scene->getComponent<SoftBodyComponent>(et);
            if (!body.debugDraw || body.nodes.empty())
                continue;

            ctx.softBodyDebug = true;
            const float breakRatio = std::max(body.breakRatio, 1e-3f);
            const float crossSize = std::max(body.nodeRadius, 0.01f) * 0.5f;
            const glm::vec3 nodeColor(0.3f, 0.8f, 1.0f);

            // Beams tint from green (at rest) to red as their strain approaches the
            // break threshold, so a fold or a stretch is visible before it snaps.
            for (const SoftBodyBeam& beam : body.beams) {
                if (beam.broken)
                    continue;

                const ve::Vec3 delta = body.nodes[beam.b].position - body.nodes[beam.a].position;
                const float length = static_cast<float>(glm::length(delta));
                const float strain = beam.restLength > 1e-6f
                    ? std::fabs(length / beam.restLength - 1.0f) : 0.0f;
                const float t = std::min(strain / breakRatio, 1.0f);
                const glm::vec3 color = glm::mix(glm::vec3(0.2f, 1.0f, 0.3f),
                                                 glm::vec3(1.0f, 0.15f, 0.1f), t);

                ctx.debugLines.push_back({ toRenderSpaceChart(body.nodes[beam.a].position, ctx), color });
                ctx.debugLines.push_back({ toRenderSpaceChart(body.nodes[beam.b].position, ctx), color });
            }

            for (const SoftBodyNode& node : body.nodes) {
                const glm::vec3 p = toRenderSpaceChart(node.position, ctx);
                const glm::vec3 axis[3] = {
                    glm::vec3(crossSize, 0.0f, 0.0f),
                    glm::vec3(0.0f, crossSize, 0.0f),
                    glm::vec3(0.0f, 0.0f, crossSize),
                };
                for (const glm::vec3& a : axis) {
                    ctx.debugLines.push_back({ p - a, nodeColor });
                    ctx.debugLines.push_back({ p + a, nodeColor });
                }
            }

            // Wheels: the strut from hub to wheel centre plus the rim circle in the
            // wheel plane, so the suspension can be tuned before any vehicle mesh
            // exists. The spoke shows the steer angle.
            if (!body.wheels.empty()) {
                using Scalar = ve::Vec3::value_type;
                const Scalar wheelRadius = static_cast<Scalar>(std::max(body.wheelRadius, 0.02f));
                const Scalar restLength = static_cast<Scalar>(std::max(body.suspensionRest, 0.02f));
                const glm::vec3 strutColor(1.0f, 0.55f, 0.15f);
                const glm::vec3 rimColor(1.0f, 0.85f, 0.2f);
                constexpr int segments = 16;

                for (const SoftBodyWheel& wheel : body.wheels) {
                    const glm::vec3 up = body.frameUp;
                    // Matches VehicleSystem: -Z forward makes a right steer a
                    // negative turn about +up.
                    glm::vec3 forward = glm::angleAxis(-wheel.steer, up) * body.frameForward;
                    glm::vec3 rimUp = up;
                    ve::Vec3 center(0.0);

                    if (wheel.bodyHandle != 0) {
                        // The rigid wheel owns its pose, rolling spin included, so
                        // the rim is drawn in the wheel's own plane.
                        center = wheel.center;
                        forward = wheel.rotation * glm::vec3(0.0f, 0.0f, -1.0f);
                        rimUp = wheel.rotation * glm::vec3(0.0f, 1.0f, 0.0f);
                    }
                    else {
                        const Scalar extension = static_cast<Scalar>(
                            wheel.grounded ? wheel.compression : 0.0f);
                        center = wheel.hub - ve::Vec3(up) *
                            (restLength - extension);
                    }
                    const ve::Vec3 upW(rimUp);
                    const ve::Vec3 forwardW(forward);

                    ctx.debugLines.push_back({ toRenderSpaceChart(wheel.hub, ctx), strutColor });
                    ctx.debugLines.push_back({ toRenderSpaceChart(center, ctx), strutColor });
                    ctx.debugLines.push_back({ toRenderSpaceChart(center, ctx), rimColor });
                    ctx.debugLines.push_back(
                        { toRenderSpaceChart(center + forwardW * wheelRadius, ctx), rimColor });

                    for (int i = 0; i < segments; ++i) {
                        const float a0 = 6.2831853f * static_cast<float>(i) / segments;
                        const float a1 = 6.2831853f * static_cast<float>(i + 1) / segments;
                        const ve::Vec3 p0 = center +
                            (forwardW * static_cast<Scalar>(std::cos(a0)) +
                             upW * static_cast<Scalar>(std::sin(a0))) * wheelRadius;
                        const ve::Vec3 p1 = center +
                            (forwardW * static_cast<Scalar>(std::cos(a1)) +
                             upW * static_cast<Scalar>(std::sin(a1))) * wheelRadius;
                        ctx.debugLines.push_back({ toRenderSpaceChart(p0, ctx), rimColor });
                        ctx.debugLines.push_back({ toRenderSpaceChart(p1, ctx), rimColor });
                    }
                }
            }
        }
    }
    void SceneRenderer::collectAllParticles(RenderContext& ctx) {
        auto particleGroup = m_scene->getRegistry().group<TransformComponent, ParticleComponent>();
        for (auto& et : particleGroup) {
            auto& comp = m_scene->getComponent<ParticleComponent>(et);

            DrawParticleCommand cmd;
            cmd.asset = comp.emitterAsset();
            cmd.data = comp.particleData();
            if (!cmd.asset || !cmd.data) continue;

            cmd.origin = m_scene->getComponent<TransformComponent>(et).position;
            cmd.tint = comp.tint;
            cmd.size = comp.particleSize;
            ctx.drawParticleCommands.push_back(cmd);
        }
    }
}
