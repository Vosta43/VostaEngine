#include "PropertyPanel.h"
#include "AssetBrowserWidget.h"
#include "AssetSaveRegistry.h"
#include "Renderer/SingleMaterial.h"
#include "Renderer/LayeredMaterial.h"
#include "Renderer/MaterialLayerAsset.h"
#include "Core/AssetConfig.h"
#include "Scene/Archive.h"
#include "Scene/Terrain/Terrain.h"
#include "Asset/TextureImporter.h"
#include "Asset/StaticMeshImporter.h"
#include "Noise/NoiseGraphResource.h"
#include "Terrain/RuleGraphResource.h"
#include "Particle/ParticleAsset.h"
#include "Audio/AudioDevice.h"
#include "Audio/SoundAsset.h"
#include "Physics/SoftBodyCollisionAsset.h"
#include "Asset/AssetLibrary.h"
#include "Asset/Utils.h"

#include "imgui.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <limits>
#include <unordered_map>
#include <unordered_set>

#define GLM_ENABLE_EXPERIMENTAL
#include <gtc/matrix_transform.hpp>
#include <gtc/matrix_inverse.hpp>
#include <gtc/type_ptr.hpp>
#include <gtx/matrix_decompose.hpp>
#include <gtx/quaternion.hpp>

namespace ve {

namespace {

    // Audition voice for the property row. Browser-side preview, not a runtime
    // voice, so pausing or stopping the scene leaves it alone.
    uint32_t s_auditionVoice = 0;

    // Above this many entities an Add Component asks first: the editor has no
    // undo, and a slip can otherwise stamp a component onto the whole scene.
    constexpr size_t kConfirmAddThreshold = 100;

    // The entity's loaded mesh and its stored path, for the soft body lattice
    // tools (both the fit and the generate button need the pair).
    Ref<StaticMesh> entityMesh(Scene& scene, uint32_t entityId, std::string* outPath) {
        auto& registry = scene.getRegistry();
        Entity entity = scene.getEntity(entityId);
        if (!registry.has<StaticMeshComponent>(entity))
            return nullptr;
        const AssetHandle handle = registry.get<StaticMeshComponent>(entity).staticMeshHandle;
        if (!handle.isValid())
            return nullptr;
        if (outPath)
            *outPath = ResourceManager::getPath<StaticMesh>(handle);
        return ResourceManager::get<StaticMesh>(handle);
    }

    // Wheel submeshes sit inside the well, where a lattice would only fight the
    // suspension; they become hubs instead.
    bool isWheelSubmesh(const std::string& name) {
        std::string lower;
        lower.reserve(name.size());
        for (char c : name)
            lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));

        static const char* kMarks[] = { "wheel", "tire", "tyre", "brake", "caliper",
                                        "_rim", "_disc" };
        for (const char* mark : kMarks) {
            if (lower.find(mark) != std::string::npos)
                return true;
        }
        return false;
    }

    // Packs a cell coordinate into a map key. Monotonic lanes, so sorting the
    // keys also orders the nodes and the bake is deterministic.
    uint64_t cellKey(const glm::ivec3& cell) {
        constexpr int64_t kLaneOffset = int64_t(1) << 20;
        constexpr int64_t kLaneMask = (int64_t(1) << 21) - 1;
        const auto lane = [](int64_t v) {
            return static_cast<uint64_t>((v + kLaneOffset) & kLaneMask);
        };
        return (lane(cell.x) << 42) | (lane(cell.y) << 21) | lane(cell.z);
    }

    // Nearest node `used` has not claimed yet. Frame and hub anchors must land on
    // distinct nodes or the differences between them degenerate.
    uint32_t nearestFreeNode(const std::vector<glm::vec3>& nodes, const glm::vec3& target,
                             std::vector<uint8_t>& used) {
        uint32_t best = UINT32_MAX;
        float bestDist = std::numeric_limits<float>::max();
        for (uint32_t i = 0; i < nodes.size(); ++i) {
            if (used[i])
                continue;
            const float d = glm::dot(nodes[i] - target, nodes[i] - target);
            if (d < bestDist) {
                bestDist = d;
                best = i;
            }
        }
        if (best != UINT32_MAX)
            used[best] = 1;
        return best;
    }

    constexpr size_t kMaxMeshLatticeNodes = 20000;
    constexpr size_t kMaxMeshLatticeBeams = 100000;

    // Vertex-binned lattice: one node per occupied cell of the body surface,
    // placed at the cell centroid, with beams to the 13 forward neighbours. No
    // inside/outside test is needed, since every vertex already lies on the
    // surface. Wheel submeshes are left out and clustered into four hubs. The
    // frame anchors are the rear-left, rear-right and front-left nodes of a
    // belt-height band, so the axis differences stay long and horizontal.
    bool buildMeshLattice(const StaticMeshResource& mesh, float cellSize,
                          SoftBodyLatticeSpec& outSpec, std::string& outNote) {
        const auto& verts = mesh.vertexBuffer;
        if (verts.empty()) {
            outNote = "mesh has no vertices";
            return false;
        }

        // A body submesh exists exactly when one is not a wheel group; with only
        // wheel groups the bake falls back to the whole mesh.
        bool anyWheelVerts = false;
        std::vector<uint8_t> isWheel(verts.size(), 0);
        // Body submesh -> part group. 0 stays "chassis / unassigned", so the
        // first body submesh is group 1 and beams that cross a boundary can be
        // recognised as seams.
        std::vector<uint16_t> vertexGroup(verts.size(), 0);
        if (!mesh.subMeshes.empty()) {
            bool hasBodyGroup = false;
            for (const auto& sub : mesh.subMeshes)
                hasBodyGroup = hasBodyGroup || !isWheelSubmesh(sub.name);

            if (hasBodyGroup) {
                for (size_t s = 0; s < mesh.subMeshes.size(); ++s) {
                    const auto& sub = mesh.subMeshes[s];
                    if (isWheelSubmesh(sub.name))
                        continue;
                    const uint16_t group = static_cast<uint16_t>(std::min<size_t>(s + 1, 65535));
                    const size_t first = std::min<size_t>(sub.firstIndex, mesh.indexBuffer.size());
                    const size_t end = std::min<size_t>(
                        first + static_cast<size_t>(sub.indexCount), mesh.indexBuffer.size());
                    for (size_t i = first; i < end; ++i) {
                        const int v = mesh.indexBuffer[i];
                        if (v < 0 || static_cast<size_t>(v) >= verts.size())
                            continue;
                        if (vertexGroup[static_cast<size_t>(v)] == 0)
                            vertexGroup[static_cast<size_t>(v)] = group;
                    }
                }

                for (const auto& sub : mesh.subMeshes) {
                    if (!isWheelSubmesh(sub.name))
                        continue;
                    const size_t first = std::min<size_t>(sub.firstIndex, mesh.indexBuffer.size());
                    const size_t end = std::min<size_t>(
                        first + static_cast<size_t>(sub.indexCount), mesh.indexBuffer.size());
                    for (size_t i = first; i < end; ++i) {
                        const int v = mesh.indexBuffer[i];
                        if (v < 0 || static_cast<size_t>(v) >= verts.size())
                            continue;
                        isWheel[static_cast<size_t>(v)] = 1;
                        anyWheelVerts = true;
                    }
                }
            }
        }

        glm::vec3 boundsMin(std::numeric_limits<float>::max());
        glm::vec3 boundsMax(-std::numeric_limits<float>::max());
        for (size_t i = 0; i < verts.size(); ++i) {
            if (isWheel[i])
                continue;
            boundsMin = glm::min(boundsMin, verts[i].position);
            boundsMax = glm::max(boundsMax, verts[i].position);
        }
        if (boundsMin.x > boundsMax.x) {
            std::fill(isWheel.begin(), isWheel.end(), 0);
            anyWheelVerts = false;
            for (const Vertex& v : verts) {
                boundsMin = glm::min(boundsMin, v.position);
                boundsMax = glm::max(boundsMax, v.position);
            }
        }

        const float cell = std::clamp(cellSize, 0.03f, 2.0f);

        struct CellBin {
            glm::vec3 sum{ 0.0f };
            uint32_t count = 0;
            glm::ivec3 coord{ 0 };
            uint16_t group = 0;
        };
        std::unordered_map<uint64_t, CellBin> bins;
        bins.reserve(verts.size() / 8 + 1);
        for (size_t i = 0; i < verts.size(); ++i) {
            if (isWheel[i])
                continue;
            const glm::vec3& p = verts[i].position;
            const glm::ivec3 coord(
                static_cast<int>(std::floor((p.x - boundsMin.x) / cell)),
                static_cast<int>(std::floor((p.y - boundsMin.y) / cell)),
                static_cast<int>(std::floor((p.z - boundsMin.z) / cell)));
            CellBin& bin = bins[cellKey(coord)];
            if (bin.count == 0)
                bin.group = vertexGroup[i];
            bin.coord = coord;
            bin.sum += p;
            ++bin.count;
        }
        if (bins.size() < 4) {
            outNote = "too few surface cells, raise Target Beam Length";
            return false;
        }
        if (bins.size() > kMaxMeshLatticeNodes) {
            outNote = "too many cells (" + std::to_string(bins.size()) +
                      "), raise Target Beam Length";
            return false;
        }

        std::vector<uint64_t> keys;
        keys.reserve(bins.size());
        for (const auto& kv : bins)
            keys.push_back(kv.first);
        std::sort(keys.begin(), keys.end());

        std::unordered_map<uint64_t, uint32_t> nodeIndex;
        nodeIndex.reserve(keys.size());
        outSpec.nodes.reserve(keys.size());
        outSpec.nodeRadius.reserve(keys.size());
        outSpec.nodeGroup.reserve(keys.size());
        for (uint64_t key : keys) {
            const CellBin& bin = bins[key];
            nodeIndex[key] = static_cast<uint32_t>(outSpec.nodes.size());
            outSpec.nodes.push_back(bin.sum / static_cast<float>(bin.count));
            outSpec.nodeRadius.push_back(0.0f);
            outSpec.nodeGroup.push_back(bin.group);
        }

        // Half of the 26-neighbourhood: every undirected cell pair once.
        static const glm::ivec3 kNeighbourOffsets[13] = {
            { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 }, { 1, 1, 0 }, { -1, 1, 0 },
            { 1, 0, 1 }, { -1, 0, 1 }, { 0, 1, 1 }, { 0, -1, 1 }, { 1, 1, 1 },
            { -1, 1, 1 }, { 1, -1, 1 }, { -1, -1, 1 },
        };
        outSpec.beams.reserve(keys.size() * 3);
        for (uint64_t key : keys) {
            const uint32_t from = nodeIndex[key];
            const glm::ivec3 base = bins[key].coord;
            for (const glm::ivec3& off : kNeighbourOffsets) {
                const auto it = nodeIndex.find(cellKey(base + off));
                if (it == nodeIndex.end())
                    continue;

                SoftBodyLatticeSpec::Beam beam;
                beam.a = from;
                beam.b = it->second;
                const uint16_t groupA = outSpec.nodeGroup[beam.a];
                const uint16_t groupB = outSpec.nodeGroup[beam.b];
                // A seam between two parts is the weak link: it is what tears.
                // The seams of one part share that part's break group, so an
                // overloaded joint lets the part go as a unit instead of one
                // beam at a time; interior beams carry no group.
                if (groupA == groupB) {
                    beam.group = 0;
                    beam.strengthScale = 1.0f;
                } else {
                    beam.group = groupA > groupB ? groupA : groupB;
                    beam.strengthScale = 0.5f;
                }
                outSpec.beams.push_back(beam);
            }
        }
        if (outSpec.beams.size() > kMaxMeshLatticeBeams) {
            outNote = "too many beams, raise Target Beam Length";
            return false;
        }

        // Collision surface: the body submeshes' triangles, with every vertex
        // mapped to the node of the cell it was binned into. Degenerate triples
        // and the duplicates UV splits create are dropped before the solver
        // sees them.
        {
            std::vector<uint32_t> vertexNode(verts.size(), UINT32_MAX);
            for (size_t i = 0; i < verts.size(); ++i) {
                if (isWheel[i])
                    continue;
                const glm::vec3& p = verts[i].position;
                const glm::ivec3 coord(
                    static_cast<int>(std::floor((p.x - boundsMin.x) / cell)),
                    static_cast<int>(std::floor((p.y - boundsMin.y) / cell)),
                    static_cast<int>(std::floor((p.z - boundsMin.z) / cell)));
                const auto it = nodeIndex.find(cellKey(coord));
                if (it != nodeIndex.end())
                    vertexNode[i] = it->second;
            }

            std::unordered_set<uint64_t> seen;
            outSpec.triangles.reserve(mesh.indexBuffer.size() / 3);

            const auto emit = [&](uint32_t i0, uint32_t i1, uint32_t i2) {
                const uint32_t n0 = vertexNode[i0];
                const uint32_t n1 = vertexNode[i1];
                const uint32_t n2 = vertexNode[i2];
                if (n0 == UINT32_MAX || n1 == UINT32_MAX || n2 == UINT32_MAX)
                    return;
                if (n0 == n1 || n1 == n2 || n0 == n2)
                    return;

                uint32_t sorted[3] = { n0, n1, n2 };
                std::sort(sorted, sorted + 3);
                const uint64_t key = (static_cast<uint64_t>(sorted[0]) << 42) |
                                     (static_cast<uint64_t>(sorted[1]) << 21) |
                                     static_cast<uint64_t>(sorted[2]);
                if (!seen.insert(key).second)
                    return;

                const uint16_t group =
                    outSpec.nodeGroup[n0] == outSpec.nodeGroup[n1] &&
                    outSpec.nodeGroup[n0] == outSpec.nodeGroup[n2]
                        ? outSpec.nodeGroup[n0]
                        : static_cast<uint16_t>(0);
                outSpec.triangles.push_back({ n0, n1, n2, group });
            };

            const auto emitRange = [&](size_t first, size_t end) {
                for (size_t i = first; i + 2 < end; i += 3) {
                    const int a = mesh.indexBuffer[i];
                    const int b = mesh.indexBuffer[i + 1];
                    const int c = mesh.indexBuffer[i + 2];
                    if (a < 0 || b < 0 || c < 0)
                        continue;
                    if (static_cast<size_t>(a) >= verts.size() ||
                        static_cast<size_t>(b) >= verts.size() ||
                        static_cast<size_t>(c) >= verts.size())
                        continue;
                    if (isWheel[a] || isWheel[b] || isWheel[c])
                        continue;
                    emit(static_cast<uint32_t>(a), static_cast<uint32_t>(b),
                         static_cast<uint32_t>(c));
                }
            };

            if (mesh.subMeshes.empty()) {
                emitRange(0, mesh.indexBuffer.size());
            } else {
                for (const auto& sub : mesh.subMeshes) {
                    if (isWheelSubmesh(sub.name))
                        continue;
                    const size_t first = std::min<size_t>(sub.firstIndex,
                                                          mesh.indexBuffer.size());
                    const size_t end = std::min<size_t>(
                        first + static_cast<size_t>(sub.indexCount), mesh.indexBuffer.size());
                    emitRange(first, end);
                }
            }
        }

        const glm::vec3 centre = (boundsMin + boundsMax) * 0.5f;
        const glm::vec3 half = (boundsMax - boundsMin) * 0.5f;

        // The frame anchors share a belt-height band so both differences stay
        // horizontal. The band widens only when it holds fewer than three nodes.
        std::vector<uint8_t> used(outSpec.nodes.size(), 0);
        std::vector<uint32_t> band;
        for (float fraction : { 0.06f, 0.15f, 0.35f }) {
            const float bandHalf = fraction * half.y;
            band.clear();
            for (uint32_t i = 0; i < outSpec.nodes.size(); ++i) {
                if (std::abs(outSpec.nodes[i].y - centre.y) <= bandHalf)
                    band.push_back(i);
            }
            if (band.size() >= 3)
                break;
        }
        if (band.size() < 3) {
            // Nodes clustered at the extremes of the height, so geometry decides
            // the frame instead of the band.
            band.clear();
            for (uint32_t i = 0; i < outSpec.nodes.size(); ++i)
                band.push_back(i);
        }
        const auto nearestInBand = [&](const glm::vec3& target) -> uint32_t {
            uint32_t best = UINT32_MAX;
            float bestDist = std::numeric_limits<float>::max();
            for (uint32_t i : band) {
                if (used[i])
                    continue;
                const float d = glm::dot(outSpec.nodes[i] - target, outSpec.nodes[i] - target);
                if (d < bestDist) {
                    bestDist = d;
                    best = i;
                }
            }
            if (best != UINT32_MAX)
                used[best] = 1;
            return best;
        };

        // computeSoftBodyChassisFrame only reads differences, so the anchors are
        // chosen for long horizontal differences rather than "centre / face":
        // rear-left is the origin, rear-right gives +X and front-left gives -Z.
        const uint32_t rearLeft = nearestInBand(glm::vec3(boundsMin.x, centre.y, boundsMax.z));
        const uint32_t rearRight = nearestInBand(glm::vec3(boundsMax.x, centre.y, boundsMax.z));
        const uint32_t frontLeft = nearestInBand(glm::vec3(boundsMin.x, centre.y, boundsMin.z));
        // Up reference only (the frame helper never reads it), so take the real
        // top-centre node rather than another band node.
        const uint32_t topCentre = nearestFreeNode(outSpec.nodes,
                                                   glm::vec3(centre.x, boundsMax.y, centre.z),
                                                   used);
        if (rearLeft == UINT32_MAX || rearRight == UINT32_MAX || frontLeft == UINT32_MAX ||
            topCentre == UINT32_MAX) {
            outNote = "mesh too small for a chassis frame";
            return false;
        }
        outSpec.frameNodes[0] = rearLeft;
        outSpec.frameNodes[1] = rearRight;
        outSpec.frameNodes[2] = topCentre;
        outSpec.frameNodes[3] = frontLeft;

        // Wheel hubs: every wheel submesh centroid is binned into the quadrant it
        // sits in relative to the body centre, then the four nearest free nodes
        // are bound to the hub like the box lattice's bottom patches.
        if (anyWheelVerts) {
            struct Cluster {
                glm::dvec3 sum{ 0.0 };
                uint64_t count = 0;
            };
            Cluster quads[4];
            for (const auto& sub : mesh.subMeshes) {
                if (!isWheelSubmesh(sub.name))
                    continue;
                const size_t first = std::min<size_t>(sub.firstIndex, mesh.indexBuffer.size());
                const size_t end = std::min<size_t>(
                    first + static_cast<size_t>(sub.indexCount), mesh.indexBuffer.size());
                glm::dvec3 sum(0.0);
                uint64_t count = 0;
                for (size_t i = first; i < end; ++i) {
                    const int v = mesh.indexBuffer[i];
                    if (v < 0 || static_cast<size_t>(v) >= verts.size())
                        continue;
                    sum += glm::dvec3(verts[static_cast<size_t>(v)].position);
                    ++count;
                }
                if (count == 0)
                    continue;
                const glm::dvec3 centroid = sum / static_cast<double>(count);
                const int quad = (centroid.x >= centre.x ? 1 : 0) |
                                 (centroid.z >= centre.z ? 2 : 0);
                quads[quad].sum += sum;
                quads[quad].count += count;
            }

            std::vector<uint8_t> hubUsed(outSpec.nodes.size(), 0);
            for (int q = 0; q < 4; ++q) {
                if (quads[q].count == 0)
                    continue;
                SoftBodyLatticeSpec::WheelAnchor wheel;
                wheel.hub = glm::vec3(quads[q].sum / static_cast<double>(quads[q].count));
                int found = 0;
                for (; found < 4; ++found) {
                    const uint32_t node = nearestFreeNode(outSpec.nodes, wheel.hub, hubUsed);
                    if (node == UINT32_MAX)
                        break;
                    wheel.nodes[found] = node;
                }
                if (found == 4)
                    outSpec.wheels.push_back(wheel);
            }
        }

        // Informational: a later box regenerate starts from the mesh's own size.
        outSpec.halfExtents = glm::max(half, glm::vec3(0.05f));
        const float longest = 2.0f * std::max({ half.x, half.y, half.z });
        outSpec.divisions = std::clamp(static_cast<int>(std::ceil(longest / cell)), 1,
                                       kMaxSoftBodyDivisions);

        outNote = std::to_string(outSpec.nodes.size()) + " nodes, " +
                  std::to_string(outSpec.beams.size()) + " beams, " +
                  std::to_string(outSpec.triangles.size()) + " tri, " +
                  std::to_string(outSpec.wheels.size()) + " wheel hubs";
        return true;
    }

}

PropertyPanel::PropertyPanel(const Ref<Scene>& sceneContext)
    : m_sceneContext(sceneContext)
{
}

void PropertyPanel::onGuiRender(EntitySelection& selection)
{
    ImGui::Begin("Properties");

    if (m_locked) {
        ImGui::TextDisabled("Play mode: editing is disabled.");
        ImGui::End();
        return;
    }

    // Applied before anything takes a component pointer, so the spawn/destroy
    // below cannot pull the storage out from under this frame's draws.
    if (m_sceneContext && m_pendingTileOp != PendingTileOp::None) {
        TerrainSubsystem terrain(*m_sceneContext);
        switch (m_pendingTileOp) {
            case PendingTileOp::Add:
                selection.setSingle(terrain.addTile(m_pendingTileCoord));
                break;
            case PendingTileOp::Remove:
                terrain.removeTile(m_pendingTileCoord);
                selection.clear();
                break;
            case PendingTileOp::EnsureSystem:
                selection.setSingle(terrain.ensureSystem());
                break;
            default:
                break;
        }
        m_pendingTileOp = PendingTileOp::None;
    }

    // Deferred for the same reason: adding a collider reallocates component
    // storage, so it must land before this frame's snapshot is taken.
    if (m_sceneContext && m_pendingFittedCollider != UINT32_MAX) {
        fitColliderToMesh(m_pendingFittedCollider);
        m_pendingFittedCollider = UINT32_MAX;
    }

    // Multi-select Add Component, deferred for the same storage reason.
    if (m_sceneContext && m_pendingMultiAdd) {
        if (const ComponentTypeInfo* info = findComponentType(m_pendingAddTypeKey)) {
            auto& registry = m_sceneContext->getRegistry();
            for (uint32_t id : m_pendingAddIds) {
                Entity entity = m_sceneContext->getEntity(id);
                if (entity.getId() == 0xFFFFFFFFu) continue;
                if (!info->present(registry, entity))
                    info->add(registry, entity);
            }
        }
        m_pendingMultiAdd = false;
        m_pendingAddIds.clear();
        // Component sets changed under the cached selection.
        m_sharedTypesForKey.clear();
    }

    if (m_confirmAddOpen) {
        ImGui::OpenPopup("Add to selection");
        if (ImGui::BeginPopupModal("Add to selection", &m_confirmAddOpen,
                                   ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Add %s to %zu entities?", m_confirmAddLabel.c_str(),
                        m_confirmAddIds.size());
            ImGui::TextDisabled("This applies immediately; the editor has no undo.");
            if (ImGui::Button("Add", ImVec2(120.0f, 0.0f))) {
                m_pendingMultiAdd = true;
                m_pendingAddTypeKey = m_confirmAddTypeKey;
                m_pendingAddIds = m_confirmAddIds;
                m_confirmAddOpen = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(120.0f, 0.0f))) {
                m_confirmAddOpen = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    }

    if (selection.active == UINT32_MAX) {
        ImGui::Text("No entity selected");
        ImGui::End();
        return;
    }

    if (selection.size() > 1) {
        drawMultiSelection(selection);
        ImGui::End();
        return;
    }

    // Mutable: the terrain tile browser jumps to a neighbouring terrain's entity.
    uint32_t selectedEntity = selection.active;

    auto& registry = m_sceneContext->getRegistry();
    auto components = registry.getComponentsForEntity(selectedEntity);

    for (auto& [typeName, compPtr] : components) {
        auto props = ReflectionSystem::getProperties(typeName);
        if (props.empty()) continue;

        // Route known component types to their custom drawers.
        if (typeName == "StaticMeshComponent") {
            drawStaticMeshComponent(selectedEntity, static_cast<StaticMeshComponent*>(compPtr));
            continue;
        }

        if (typeName == "SoftBodyComponent") {
            drawSoftBodyComponent(selectedEntity, static_cast<SoftBodyComponent*>(compPtr));
            continue;
        }

        if (typeName == "TerrainComponent") {
            drawTerrainComponent(selectedEntity, static_cast<TerrainComponent*>(compPtr));
            continue;
        }

        if (typeName == "TerrainSystemComponent") {
            drawTerrainSystemComponent(static_cast<TerrainSystemComponent*>(compPtr));
            continue;
        }

        // Default: use the reflection-based generic property drawer.
        if (ImGui::CollapsingHeader(typeName.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
            for (auto& prop : props) {
                drawProperty(typeName, compPtr, prop);
            }
        }
    }

    if (selectedEntity != selection.active)
        selection.setSingle(selectedEntity);

    ImGui::Separator();

    if (ImGui::Button("Add Component", ImVec2(-1.0f, 0.0f))) {
        m_showAddComponentPopup = true;
        m_componentSearch[0] = '\0';
    }

    drawAddComponentPopup({ selectedEntity });

    ImGui::End();
}

// Add Component list. `targets` is the whole selection: an entry is offered
// unless every target already owns it, and picking one broadcasts the add.
void PropertyPanel::drawAddComponentPopup(const std::vector<uint32_t>& targets)
{
    if (!m_showAddComponentPopup)
        return;

    ImVec2 popupSize(320.0f, 400.0f);
    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(popupSize, ImGuiCond_Appearing);
    ImGui::OpenPopup("Add Component");
    if (ImGui::BeginPopupModal("Add Component", &m_showAddComponentPopup, ImGuiWindowFlags_NoResize)) {
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##componentSearch", "Search component...", m_componentSearch, sizeof(m_componentSearch));
        ImGui::Separator();

        // Lowercase the query once for case-insensitive matching.
        std::string query = m_componentSearch;
        std::transform(query.begin(), query.end(), query.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        auto& registry = m_sceneContext->getRegistry();

        ImGui::BeginChild("##componentList");
        std::string currentCategory;
        for (const auto& info : componentRegistry()) {
            // Hide components every target already has.
            bool presentOnAll = true;
            for (uint32_t id : targets) {
                Entity entity = m_sceneContext->getEntity(id);
                if (entity.getId() == 0xFFFFFFFFu || !info.present(registry, entity)) {
                    presentOnAll = false;
                    break;
                }
            }
            if (presentOnAll) continue;

            std::string lowerName = info.displayName;
            std::transform(lowerName.begin(), lowerName.end(), lowerName.begin(),
                [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (lowerName.find(query) == std::string::npos) continue;

            if (info.category != currentCategory) {
                currentCategory = info.category;
                ImGui::Separator();
                ImGui::TextDisabled("%s", currentCategory.c_str());
            }

            if (ImGui::Selectable(info.displayName)) {
                m_showAddComponentPopup = false;
                m_pendingAddTypeKey = info.typeKey;
                m_pendingAddIds = targets;
                m_pendingMultiAdd = true;
                if (targets.size() > kConfirmAddThreshold) {
                    // Hold the batch until the user confirms.
                    m_pendingMultiAdd = false;
                    m_confirmAddOpen = true;
                    m_confirmAddLabel = info.displayName;
                    m_confirmAddTypeKey = info.typeKey;
                    m_confirmAddIds = targets;
                }
            }
        }
        ImGui::EndChild();

        ImGui::EndPopup();
    }
}

// Multi-select editing: only component types that every selected entity shares
// are offered. Values come from the active entity, and an edited property is
// copied to the rest of the selection through ReflectionProperty::assign.
void PropertyPanel::drawMultiSelection(EntitySelection& selection)
{
    if (!m_sceneContext) {
        ImGui::Text("No scene");
        return;
    }

    auto& registry = m_sceneContext->getRegistry();

    ImGui::Text("%zu entities selected", selection.size());
    ImGui::TextDisabled("Shared components only; values shown are the active entity's.");

    auto componentOfType = [&](uint32_t id, const std::string& typeName) -> void* {
        for (auto& [name, ptr] : registry.getComponentsForEntity(id))
            if (name == typeName) return ptr;
        return nullptr;
    };

    // Shared component types, cached per selection: walking every selected
    // entity per frame would stall the panel on a large selection (Ctrl+A on the
    // San Miguel scene is thousands of entities). Only type names are cached --
    // component pointers are looked up on the frame of an edit, because the
    // editor's agent/tools can reallocate a pool while a selection is held.
    if (m_sharedTypesForKey != selection.ids) {
        m_sharedTypesForKey = selection.ids;
        m_sharedTypes.clear();

        std::vector<std::pair<std::string, int>> counts;
        for (uint32_t id : selection.ids) {
            for (auto& [name, ptr] : registry.getComponentsForEntity(id)) {
                auto it = std::find_if(counts.begin(), counts.end(),
                    [&name](const auto& entry) { return entry.first == name; });
                if (it == counts.end())
                    counts.emplace_back(name, 1);
                else
                    ++it->second;
            }
        }

        const int total = static_cast<int>(selection.ids.size());
        for (auto& [name, count] : counts)
            if (count == total)
                m_sharedTypes.push_back(name);
    }

    auto components = registry.getComponentsForEntity(selection.active);

    for (auto& [typeName, compPtr] : components) {
        auto props = ReflectionSystem::getProperties(typeName);
        if (props.empty()) continue;

        if (std::find(m_sharedTypes.begin(), m_sharedTypes.end(), typeName) == m_sharedTypes.end())
            continue;

        if (!ImGui::CollapsingHeader(typeName.c_str(), ImGuiTreeNodeFlags_DefaultOpen))
            continue;

        for (auto& prop : props) {
            // Material/texture widgets edit an asset or a preview rather than a
            // component value, so they stay single-select only.
            if (prop.uiType == "material" || prop.uiType == "texture" ||
                prop.uiType == "skyboxtexture") {
                ImGui::TextDisabled("%s (single-select only)", prop.name.c_str());
                continue;
            }

            if (!drawProperty(typeName, compPtr, prop))
                continue;

            // The drawer already wrote the active entity; spread that value.
            void* srcPtr = ReflectionSystem::get(typeName, compPtr, prop.name);
            if (!srcPtr || !prop.assign) continue;

            for (uint32_t id : selection.ids) {
                if (id == selection.active) continue;
                void* otherComp = componentOfType(id, typeName);
                if (!otherComp) continue;
                if (void* dstPtr = ReflectionSystem::get(typeName, otherComp, prop.name))
                    prop.assign(dstPtr, srcPtr);
            }
        }
    }

    ImGui::Separator();
    if (ImGui::Button("Add Component", ImVec2(-1.0f, 0.0f))) {
        m_showAddComponentPopup = true;
        m_componentSearch[0] = '\0';
    }
    drawAddComponentPopup(selection.ids);
}

// -----------------------------------------------------------------------
// Generic property drawing: routes to per-uiType drawers.
// -----------------------------------------------------------------------
bool PropertyPanel::drawProperty(const std::string& typeName, void* compPtr, const ReflectionProperty& prop)
{
    void* ptr = ReflectionSystem::get(typeName, compPtr, prop.name);
    if (!ptr) return false;

    // If this property has sub-properties (e.g. a nested struct), recurse. The
    // caller broadcasts the whole struct when any leaf changed.
    auto subProps = ReflectionSystem::getProperties(prop.typeName);
    if (!subProps.empty()) {
        bool changed = false;
        bool open = ImGui::TreeNodeEx(prop.name.c_str(), ImGuiTreeNodeFlags_DefaultOpen);
        if (open) {
            for (auto& subProp : subProps) {
                changed |= drawProperty(prop.typeName, ptr, subProp);
            }
            ImGui::TreePop();
        }
        return changed;
    }

    // Dispatch by uiType.
    if (prop.uiType == "drag") {
        return drawDragProperty(typeName, ptr, prop);
    } else if (prop.uiType == "input") {
        return drawInputProperty(ptr, prop);
    } else if (prop.uiType == "bool") {
        return drawBoolProperty(ptr, prop);
    } else if (prop.uiType == "material") {
        drawMaterialProperty(ptr, prop);
        return false;
    } else if (prop.uiType == "texture") {
        drawTextureProperty(ptr);
        return false;
    }
    else if (prop.uiType == "skyboxtexture") {
        drawSkyboxTextureProperty(ptr);
        return false;
    }
    // Asset-handle kinds with no bespoke preview: one generic row each, so a
    // component that declares one of these is editable without a custom drawer.
    else if (prop.uiType == "mesh" || prop.uiType == "noise" ||
             prop.uiType == "terrain_rule" || prop.uiType == "hud" ||
             prop.uiType == "particle" || prop.uiType == "sound" ||
             prop.uiType == "softbody") {
        return drawAssetHandleProperty(ptr, prop);
    } else if (prop.uiType == "combo") {
        return drawComboProperty(ptr, prop);
    }

    ImGui::Text("%s", prop.name.c_str());
    return false;
}

// -----------------------------------------------------------------------
// Per-uiType drawers
// -----------------------------------------------------------------------
bool PropertyPanel::drawDragProperty(const std::string& typeName, void* ptr, const ReflectionProperty& prop)
{
    // Per-property "speed=" metadata wins; otherwise scale to the value range
    // so a full drag sweeps ~1% of [min,max] per frame. "format=" overrides the
    // default "%.3f" display when a property needs sub-milli precision.
    float speed = (prop.speed > 0.0f)
        ? prop.speed
        : (prop.maxValue > prop.minValue) ? (prop.maxValue - prop.minValue) * 0.01f : 0.1f;
    const char* fmt = prop.format.empty() ? "%.3f" : prop.format.c_str();

    // Generic mat4 drawer: decompose into TRS so any matrix property is editable,
    // not only the one that happens to be named "transform".
    if (prop.typeName == "glm::mat4") {
        glm::mat4& mat = *static_cast<glm::mat4*>(ptr);

        glm::vec3 scale, translation, skew;
        glm::vec4 perspective;
        glm::quat rotation;
        glm::decompose(mat, scale, rotation, translation, skew, perspective);
        glm::vec3 eulerDegrees = glm::degrees(glm::eulerAngles(rotation));

        bool changed = false;
        changed |= ImGui::DragFloat3("Position", glm::value_ptr(translation), speed, prop.minValue, prop.maxValue);
        changed |= ImGui::DragFloat3("Rotation", glm::value_ptr(eulerDegrees), 0.5f);
        changed |= ImGui::DragFloat3("Scale", glm::value_ptr(scale), 0.01f);

        // Recompose only on an actual edit: an untouched matrix must not travel
        // through decompose/recompose, which would drift anything carrying shear
        // or a negative scale.
        if (changed) {
            mat = glm::translate(glm::mat4(1.0f), translation)
                * glm::mat4_cast(glm::quat(glm::radians(eulerDegrees)))
                * glm::scale(glm::mat4(1.0f), scale);
        }
        return changed;
    }

    // Authoritative world position: double in a large-world build, but ImGui
    // drags are float32. Edit a mirror and fold the (small, precise) delta back
    // in, rather than writing the mirror, which would quantize a planet-scale
    // position to the float grid on every frame the row is visible.
    if (prop.typeName == "ve::Vec3") {
        ve::Vec3& pos = *static_cast<ve::Vec3*>(ptr);
        const glm::vec3 mirror = glm::vec3(pos);
        glm::vec3 edited = mirror;
        const bool changed = ImGui::DragFloat3(prop.name.c_str(), glm::value_ptr(edited), speed,
            prop.minValue, prop.maxValue, fmt);
        if (changed)
            pos += ve::Vec3(edited - mirror);
        return changed;
    }

    // Rotation, presented as Euler degrees. Recompose only on an edit so an
    // untouched quaternion is not pushed through eulerAngles/degrees each frame,
    // which would re-quantize it.
    if (prop.typeName == "glm::quat") {
        glm::quat& q = *static_cast<glm::quat*>(ptr);
        glm::vec3 eulerDegrees = glm::degrees(glm::eulerAngles(q));
        const bool changed = ImGui::DragFloat3(prop.name.c_str(), glm::value_ptr(eulerDegrees), 0.5f);
        if (changed)
            q = glm::quat(glm::radians(eulerDegrees));
        return changed;
    }

    // Generic vec2 drag — exposes XY (e.g. cloud wind direction).
    if (prop.typeName == "glm::vec2") {
        glm::vec2& vec = *static_cast<glm::vec2*>(ptr);
        return ImGui::DragFloat2(prop.name.c_str(), glm::value_ptr(vec), speed, prop.minValue, prop.maxValue, fmt);
    }

    // Generic vec3 drag — exposes XYZ.
    if (prop.typeName == "glm::vec3") {
        glm::vec3& vec = *static_cast<glm::vec3*>(ptr);
        return ImGui::DragFloat3(prop.name.c_str(), glm::value_ptr(vec), speed, prop.minValue, prop.maxValue, fmt);
    }

    // Generic vec4 drag — exposes 4 components (e.g. shape FBM weights).
    if (prop.typeName == "glm::vec4") {
        glm::vec4& vec = *static_cast<glm::vec4*>(ptr);
        return ImGui::DragFloat4(prop.name.c_str(), glm::value_ptr(vec), speed, prop.minValue, prop.maxValue, fmt);
    }

    // Integer drag — the generic float path would reinterpret int storage as
    // float, so handle int-typed properties explicitly before that cast.
    if (prop.typeName == "int") {
        int* val = static_cast<int*>(ptr);
        return ImGui::DragInt(prop.name.c_str(), val, std::max(1.0f, speed), (int)prop.minValue, (int)prop.maxValue);
    }

    // Integer vec2 (e.g. a grid coordinate).
    if (prop.typeName == "glm::ivec2") {
        glm::ivec2& val = *static_cast<glm::ivec2*>(ptr);
        return ImGui::DragInt2(prop.name.c_str(), glm::value_ptr(val), std::max(1.0f, speed),
            (int)prop.minValue, (int)prop.maxValue);
    }

    if (prop.typeName == "float") {
        return ImGui::DragFloat(prop.name.c_str(), static_cast<float*>(ptr), speed, prop.minValue, prop.maxValue, fmt);
    }

    // Unknown scalar type: display read-only rather than reinterpret the storage
    // as a float, which silently corrupts any type that is not 4 bytes wide.
    ImGui::TextDisabled("%s (unsupported type: %s)", prop.name.c_str(), prop.typeName.c_str());
    return false;
}

bool PropertyPanel::drawInputProperty(void* ptr, const ReflectionProperty& prop)
{
    std::string* val = static_cast<std::string*>(ptr);
    std::vector<char> buf(val->begin(), val->end());
    buf.push_back('\0');
    buf.resize(256, '\0');
    if (ImGui::InputText(prop.name.c_str(), buf.data(), buf.size())) {
        *val = std::string(buf.data());
        return true;
    }
    return false;
}

bool PropertyPanel::drawBoolProperty(void* ptr, const ReflectionProperty& prop)
{
    bool* val = static_cast<bool*>(ptr);
    return ImGui::Checkbox(prop.name.c_str(), val);
}

void PropertyPanel::drawMaterialProperty(void* ptr, const ReflectionProperty& prop)
{
    AssetHandle* materialHandle = static_cast<AssetHandle*>(ptr);

    if (!materialHandle->isValid()) {
        ImGui::Text("%s: Invalid", prop.name.c_str());
        return;
    }

    auto material = std::dynamic_pointer_cast<SingleMaterial>(ResourceManager::get<Material>(*materialHandle));
    if (!material) {
        ImGui::Text("%s: Not loaded", prop.name.c_str());
        return;
    }

    if (ImGui::TreeNode(prop.name.c_str())) {
        drawTexturePropertyWidget("Albedo",   material->albedoMapHandle, *materialHandle);
        drawTexturePropertyWidget("Normal",   material->normalMapHandle, *materialHandle);
        drawTexturePropertyWidget("Metallic", material->metallicMapHandle, *materialHandle);
        drawTexturePropertyWidget("Roughness", material->roughnessMapHandle, *materialHandle);
        drawTexturePropertyWidget("AO",       material->aoMapHandle, *materialHandle);
        ImGui::Separator();
        if (ImGui::Button("Open Material Editor")) {
            if (m_onOpenMaterialEditor && materialHandle->isValid()) {
                m_onOpenMaterialEditor(*materialHandle);
            }
        }
        ImGui::TreePop();
    }
}

void PropertyPanel::drawTextureProperty(void* ptr)
{
    AssetHandle* handle = static_cast<AssetHandle*>(ptr);
    drawTexturePropertyWidget("Texture", *handle, AssetHandle());
}

void PropertyPanel::drawSkyboxTextureProperty(void* ptr)
{
    AssetHandle* handle = static_cast<AssetHandle*>(ptr);

    float imageSize = 64.0f;
    if (handle->isValid()) {
        auto tex = ResourceManager::get<TextureCubeMap>(*handle);
        if (tex && tex->getRendererID() != 0) {
            ImTextureID texID = (ImTextureID)(uintptr_t)tex->getRendererID();
            ImGui::Image(texID, ImVec2(imageSize, imageSize));
        } else {
            ImGui::Button("?", ImVec2(imageSize, imageSize));
        }
    } else {
        ImGui::Button("Empty", ImVec2(imageSize, imageSize));
    }

    ImGui::SameLine();
    ImGui::BeginGroup();
    ImGui::Text("Skybox Texture");

    if (AssetBrowser::ResourceCombo<TextureCubeMap>("##combo", *handle,
        [](AssetHandle h, float size) {
            auto tex = ResourceManager::get<TextureCubeMap>(h);
            if (tex && tex->getRendererID() != 0) {
                ImTextureID texID = (ImTextureID)(uintptr_t)tex->getRendererID();
                ImGui::Image(texID, ImVec2(size, size));
            } else {
                ImGui::Button("?", ImVec2(size, size));
            }
        }, 24.0f))
    {
    }

    ImGui::SameLine();

    if (ImGui::Button("Clear")) {
        *handle = AssetHandle();
    }
    
    static AssetHandle m_tempTexture2DHandle;

    if (ImGui::Button("Cast From Texture")) {
        ImGui::OpenPopup("##CastTexturePopup");
    }

    if (ImGui::BeginPopup("##CastTexturePopup")) {
        ImGui::Text("Select Texture2D to convert to CubeMap:");
        ImGui::Separator();

        if (AssetBrowser::ResourceCombo<Texture2D>("##castCombo", m_tempTexture2DHandle,
            [](AssetHandle h, float size) {
                auto tex = ResourceManager::get<Texture2D>(h);
                if (tex && tex->getRendererID() != 0) {
                    ImTextureID texID = (ImTextureID)(uintptr_t)tex->getRendererID();
                    ImGui::Image(texID, ImVec2(size, size));
                }
                else {
                    ImGui::Button("?", ImVec2(size, size));
                }
            }, 24.0f))
        {
            std::string srcPath = ResourceManager::getPath<Texture2D>(m_tempTexture2DHandle);

            AssetHandle existing = ResourceManager::find<TextureCubeMap>(srcPath);
            if (existing.isValid()) {
                *handle = existing;
            }
            else {
                *handle = ResourceManager::store<TextureCubeMap>(srcPath);
            }

            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }


    ImGui::EndGroup();
}

// Generic row for the asset kinds that have no bespoke widget: label, search
// combo, clear. The uiType picks the resource table the combo lists.
bool PropertyPanel::drawAssetHandleProperty(void* ptr, const ReflectionProperty& prop)
{
    AssetHandle* handle = static_cast<AssetHandle*>(ptr);
    bool changed = false;

    ImGui::PushID(prop.name.c_str());
    ImGui::Text("%s", prop.name.c_str());

    if (prop.uiType == "mesh") {
        changed = AssetBrowser::ResourceCombo<StaticMesh>("##combo", *handle,
            [](AssetHandle h, float size) {
                auto thumb = ThumbnailRenderer::getStaticMeshThumbnail(h);
                if (thumb && thumb->getRendererID() != 0) {
                    ImTextureID texID = (ImTextureID)(uintptr_t)thumb->getRendererID();
                    ImGui::Image(texID, ImVec2(size, size), ImVec2(0, 1), ImVec2(1, 0));
                } else {
                    ImGui::Button("?", ImVec2(size, size));
                }
            }, 32.0f);
    } else if (prop.uiType == "noise") {
        changed = AssetBrowser::ResourceCombo<NoiseGraphResource>("##combo", *handle,
            [](AssetHandle, float size) { ImGui::Button("?", ImVec2(size, size)); }, 24.0f);
    } else if (prop.uiType == "terrain_rule") {
        changed = AssetBrowser::ResourceCombo<TerrainRuleGraphResource>("##combo", *handle,
            [](AssetHandle, float size) { ImGui::Button("?", ImVec2(size, size)); }, 24.0f);
    } else if (prop.uiType == "hud") {
        changed = AssetBrowser::ResourceCombo<HudAsset>("##combo", *handle,
            [](AssetHandle, float size) { ImGui::Button("?", ImVec2(size, size)); }, 24.0f);
    } else if (prop.uiType == "particle") {
        changed = AssetBrowser::ResourceCombo<ParticleAsset>("##combo", *handle,
            [](AssetHandle, float size) { ImGui::Button("?", ImVec2(size, size)); }, 24.0f);
    } else if (prop.uiType == "softbody") {
        changed = AssetBrowser::ResourceCombo<SoftBodyCollisionAsset>("##combo", *handle,
            [](AssetHandle, float size) { ImGui::Button("?", ImVec2(size, size)); }, 24.0f);
    } else if (prop.uiType == "sound") {
        changed = AssetBrowser::ResourceCombo<SoundAsset>("##combo", *handle,
            [](AssetHandle, float size) { ImGui::Button("?", ImVec2(size, size)); }, 24.0f);

        ImGui::SameLine();
        if (ImGui::SmallButton("Play") && handle->isValid()) {
            AudioDevice& audio = AudioDevice::get();
            if (s_auditionVoice != 0 && audio.hasVoice(s_auditionVoice))
                audio.stopVoice(s_auditionVoice);
            AudioVoiceParams params;
            params.bus = SoundBus::Sfx;
            s_auditionVoice = audio.playVoice(*handle, params, Vec3(0.0));
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Stop") && s_auditionVoice != 0) {
            AudioDevice::get().stopVoice(s_auditionVoice);
            s_auditionVoice = 0;
        }
    }

    ImGui::SameLine();
    if (ImGui::Button("Clear")) {
        *handle = AssetHandle();
        changed = true;
    }
    ImGui::PopID();
    return changed;
}

// Enum-valued int with the labels listed in the property meta.
bool PropertyPanel::drawComboProperty(void* ptr, const ReflectionProperty& prop)
{
    int* value = static_cast<int*>(ptr);
    if (prop.options.empty()) {
        ImGui::Text("%s: %d", prop.name.c_str(), *value);
        return false;
    }

    const int count = static_cast<int>(prop.options.size());
    int current = std::clamp(*value, 0, count - 1);

    bool changed = false;
    if (ImGui::BeginCombo(prop.name.c_str(), prop.options[static_cast<size_t>(current)].c_str())) {
        for (int i = 0; i < count; ++i) {
            if (ImGui::Selectable(prop.options[static_cast<size_t>(i)].c_str(), i == current)) {
                *value = i;
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

// -----------------------------------------------------------------------
// Component-level custom drawers
// -----------------------------------------------------------------------
void PropertyPanel::fitColliderToMesh(uint32_t entityId)
{
    auto& registry = m_sceneContext->getRegistry();
    Entity entity = m_sceneContext->getEntity(entityId);
    if (!registry.has<StaticMeshComponent>(entity) || !registry.has<TransformComponent>(entity))
        return;

    auto mesh = ResourceManager::get<StaticMesh>(
        registry.get<StaticMeshComponent>(entity).staticMeshHandle);
    if (!mesh)
        return;

    const glm::vec3 scale = glm::abs(registry.get<TransformComponent>(entity).scale);
    const glm::vec3 half = glm::abs(mesh->getAabbMax() - mesh->getAabbMin()) * scale * 0.5f;

    RigidBodyComponent* body = registry.has<RigidBodyComponent>(entity)
        ? &registry.get<RigidBodyComponent>(entity)
        : &m_sceneContext->assignComponent<RigidBodyComponent>(entity);

    switch (body->shape) {
        case 0: // Box
            body->halfExtents = glm::max(half, glm::vec3(0.01f));
            break;
        case 1: // Sphere
            body->radius = std::max({ half.x, half.y, half.z, 0.01f });
            break;
        case 2: // Capsule
            body->radius = std::max(half.x, half.z);
            body->halfHeight = std::max(half.y - body->radius, 0.01f);
            break;
        default:
            break;
    }
}

void PropertyPanel::rebakeMeshAsset(uint32_t entityId)
{
    auto& registry = m_sceneContext->getRegistry();
    Entity entity = m_sceneContext->getEntity(entityId);
    if (!registry.has<StaticMeshComponent>(entity))
        return;

    const AssetHandle handle = registry.get<StaticMeshComponent>(entity).staticMeshHandle;
    const std::string path = ResourceManager::getPath<StaticMesh>(handle);
    if (path.empty() || utils::getExtension(path) != ".veasset") {
        VE_CORE_ERROR_PRINT("Rebake: %s is not a baked .veasset mesh.", path.c_str());
        return;
    }
    if (vfs::isArchived(path)) {
        VE_CORE_ERROR_PRINT("Rebake: %s lives in an archive and cannot be written back.",
                            path.c_str());
        return;
    }

    // Rebuild a private copy first: the live resource has to stay drawable until
    // the rebuilt file is complete.
    Ref<StaticMeshResource> resource = StaticMeshImporter::loadFromAsset(toAbsolute(path));
    if (!resource) {
        VE_CORE_ERROR_PRINT("Rebake: cannot read %s.", path.c_str());
        return;
    }

    const size_t before = resource->vertexBuffer.size();
    StaticMeshImporter::rebake(*resource);
    const size_t after = resource->vertexBuffer.size();
    if (!StaticMeshImporter::saveToAsset(resource, toAbsolute(path))) {
        VE_CORE_ERROR_PRINT("Rebake: cannot write %s.", path.c_str());
        return;
    }
    resource = nullptr;

    // Refill the slot in place (same handle, same path) so the viewport picks up
    // the rebuilt geometry without reloading the scene.
    ThumbnailRenderer::invalidateMesh(handle);
    ResourceManager::getStorage<StaticMesh>().unload(handle);
    if (!ResourceManager::store<StaticMesh>(path).isValid())
        VE_CORE_ERROR_PRINT("Rebake: reload of %s failed.", path.c_str());

    VE_CORE_SUCCESS_PRINT("Rebaked %s: %zu -> %zu vertices", path.c_str(), before, after);
}

void PropertyPanel::bakeDeformMeshAsset(uint32_t entityId)
{
    auto& registry = m_sceneContext->getRegistry();
    Entity entity = m_sceneContext->getEntity(entityId);
    if (!registry.has<StaticMeshComponent>(entity))
        return;

    StaticMeshComponent& comp = registry.get<StaticMeshComponent>(entity);
    const std::string path = ResourceManager::getPath<StaticMesh>(comp.staticMeshHandle);
    if (path.empty() || utils::getExtension(path) != ".veasset") {
        VE_CORE_ERROR_PRINT("Deform mesh: %s is not a baked .veasset mesh.", path.c_str());
        return;
    }
    if (vfs::isArchived(path)) {
        VE_CORE_ERROR_PRINT("Deform mesh: %s lives in an archive and cannot be written.",
                            path.c_str());
        return;
    }

    Ref<StaticMeshResource> source = StaticMeshImporter::loadFromAsset(toAbsolute(path));
    if (!source) {
        VE_CORE_ERROR_PRINT("Deform mesh: cannot read %s.", path.c_str());
        return;
    }

    // <mesh>.veasset -> <mesh>.deform.veasset, next to the source.
    std::filesystem::path out(path);
    out.replace_extension();
    const std::string outPath =
        (out.parent_path() / (out.filename().string() + ".deform.veasset")).string();

    if (!StaticMeshImporter::bakeDeformMesh(*source, 2, toAbsolute(outPath))) {
        VE_CORE_ERROR_PRINT("Deform mesh: bake of %s failed.", outPath.c_str());
        return;
    }
    source = nullptr;

    // Assign it: the deform mesh is what the body renders and skins. The source
    // stays on disk (and in the mesh combo) if the body needs a finer mesh later.
    const AssetHandle handle = ResourceManager::store<StaticMesh>(outPath);
    if (!handle.isValid()) {
        VE_CORE_ERROR_PRINT("Deform mesh: %s was written but does not load.",
                            outPath.c_str());
        return;
    }
    comp.submeshEntries.clear();
    comp.staticMeshHandle = handle;
    ThumbnailRenderer::invalidateMesh(handle);

    VE_CORE_SUCCESS_PRINT("Deform mesh written to %s and assigned.", outPath.c_str());
}

void PropertyPanel::fitSoftBodyLatticeToMesh(uint32_t entityId)
{
    auto& registry = m_sceneContext->getRegistry();
    Entity entity = m_sceneContext->getEntity(entityId);
    if (!registry.has<SoftBodyComponent>(entity))
        return;

    auto mesh = entityMesh(*m_sceneContext, entityId, nullptr);
    if (!mesh)
        return;

    SoftBodyComponent& body = registry.get<SoftBodyComponent>(entity);

    // Local AABB: the lattice is scaled by the transform when the solver builds
    // its nodes, so the bind transform must not be baked into the extents.
    const glm::vec3 half = glm::max(glm::abs(mesh->getAabbMax() - mesh->getAabbMin()) * 0.5f,
                                    glm::vec3(0.05f));
    body.halfExtents = half;

    // One divisions value covers all axes, so size the cells from the longest
    // one: every other axis then gets equal or shorter beams.
    const float longest = 2.0f * std::max({ half.x, half.y, half.z });
    const float target = std::max(m_softBodyTargetBeamLength, 0.01f);
    body.divisions = std::clamp(static_cast<int>(std::ceil(longest / target)), 1, 8);

    // A baked lattice no longer follows the parameters by itself.
    if (body.collisionAsset.isValid())
        writeCollisionAsset(entityId);
}

bool PropertyPanel::writeCollisionAsset(uint32_t entityId)
{
    auto& registry = m_sceneContext->getRegistry();
    Entity entity = m_sceneContext->getEntity(entityId);
    if (!registry.has<SoftBodyComponent>(entity))
        return false;

    SoftBodyComponent& body = registry.get<SoftBodyComponent>(entity);

    std::string meshPath;
    entityMesh(*m_sceneContext, entityId, &meshPath);

    const SoftBodyLatticeSpec spec = buildBoxLattice(body.halfExtents, body.divisions,
                                                      body.wheelInset);
    return saveCollisionLattice(entityId, meshPath, spec);
}

bool PropertyPanel::writeMeshLattice(uint32_t entityId)
{
    auto& registry = m_sceneContext->getRegistry();
    Entity entity = m_sceneContext->getEntity(entityId);
    if (!registry.has<SoftBodyComponent>(entity))
        return false;

    std::string meshPath;
    if (!entityMesh(*m_sceneContext, entityId, &meshPath) || meshPath.empty()) {
        VE_CORE_ERROR_PRINT("SoftBody: assign a static mesh before generating a lattice.");
        return false;
    }

    // Binning needs the CPU resource, not the uploaded GPU mesh.
    const std::string resolved = toAbsolute(meshPath);
    Ref<StaticMeshResource> mesh = utils::getExtension(resolved) == ".veasset"
        ? StaticMeshImporter::loadFromAsset(resolved)
        : StaticMeshImporter::importFromFile(resolved);
    if (!mesh) {
        VE_CORE_ERROR_PRINT("SoftBody: cannot read the mesh at %s", meshPath.c_str());
        return false;
    }

    SoftBodyLatticeSpec spec;
    std::string note;
    if (!buildMeshLattice(*mesh, m_softBodyTargetBeamLength, spec, note)) {
        VE_CORE_ERROR_PRINT("SoftBody: mesh lattice failed: %s", note.c_str());
        return false;
    }

    SoftBodyComponent& body = registry.get<SoftBodyComponent>(entity);
    body.halfExtents = spec.halfExtents;
    body.divisions = spec.divisions;

    if (!saveCollisionLattice(entityId, meshPath, spec))
        return false;

    const std::string path = ResourceManager::getPath<SoftBodyCollisionAsset>(body.collisionAsset);
    VE_CORE_SUCCESS_PRINT("SoftBody: mesh lattice (%s) written to %s", note.c_str(),
                          path.c_str());
    return true;
}

bool PropertyPanel::saveCollisionLattice(uint32_t entityId, const std::string& meshPath,
                                         const SoftBodyLatticeSpec& spec)
{
    auto& registry = m_sceneContext->getRegistry();
    Entity entity = m_sceneContext->getEntity(entityId);
    if (!registry.has<SoftBodyComponent>(entity))
        return false;

    SoftBodyComponent& body = registry.get<SoftBodyComponent>(entity);

    // Rewrite the assigned file when there is one, so re-baking does not leave
    // a second asset behind; otherwise place the bake next to the fitted mesh.
    std::string path;
    if (body.collisionAsset.isValid())
        path = ResourceManager::getPath<SoftBodyCollisionAsset>(body.collisionAsset);

    if (path.empty()) {
        if (meshPath.empty()) {
            VE_CORE_ERROR_PRINT("SoftBody: assign a static mesh before generating a lattice asset.");
            return false;
        }
        const std::filesystem::path src(meshPath);
        path = (src.parent_path() / (src.stem().string() + ".softbody.veasset")).string();
    }

    if (!SoftBodyCollisionAsset::saveToAsset(spec, meshPath, path)) {
        VE_CORE_ERROR_PRINT("SoftBody: failed to write collision lattice %s", path.c_str());
        return false;
    }

    AssetHandle handle = ResourceManager::find<SoftBodyCollisionAsset>(path);
    if (handle.isValid())
        SoftBodyCollisionAsset::refreshFromFile(path);
    else
        handle = ResourceManager::store<SoftBodyCollisionAsset>(path);

    if (!handle.isValid()) {
        VE_CORE_ERROR_PRINT("SoftBody: wrote %s but could not register it", path.c_str());
        return false;
    }

    body.collisionAsset = handle;
    AssetLibrary::get().refresh();
    AssetLibrary::get().notifyChanged();
    VE_CORE_SUCCESS_PRINT("SoftBody: collision lattice written to %s", path.c_str());
    return true;
}

void PropertyPanel::drawSoftBodyComponent(uint32_t entityId, SoftBodyComponent* comp)
{
    const auto& props = ReflectionSystem::getProperties("SoftBodyComponent");

    if (!ImGui::CollapsingHeader("SoftBodyComponent", ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }

    const bool hasLattice = comp->collisionAsset.isValid();
    if (hasLattice)
        ImGui::TextDisabled("The assigned asset owns the layout; regenerate to apply box changes.");

    for (const auto& prop : props)
        drawProperty("SoftBodyComponent", comp, prop);

    ImGui::Separator();
    ImGui::TextDisabled("Collision Lattice");

    const auto mesh = entityMesh(*m_sceneContext, entityId, nullptr);
    const bool hasMesh = mesh != nullptr;

    ImGui::SetNextItemWidth(180.0f);
    ImGui::DragFloat("Target Beam Length", &m_softBodyTargetBeamLength, 0.005f, 0.05f, 5.0f, "%.3f");
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Box fit derives divisions from it; the mesh bake uses it as the cell\n"
                          "size. The box solver clamps divisions to 8.");

    ImGui::BeginDisabled(!hasMesh);
    if (ImGui::Button("Fit Lattice to Mesh", ImVec2(-1.0f, 0.0f)))
        fitSoftBodyLatticeToMesh(entityId);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (!hasMesh)
            ImGui::SetTooltip("Assign a static mesh first.");
        else
            ImGui::SetTooltip("Take half extents from the mesh's local AABB and divisions from\n"
                              "the target beam length. The transform scale is applied at runtime.");
    }

    ImGui::BeginDisabled(!hasMesh);
    if (ImGui::Button("Generate Lattice From Mesh", ImVec2(-1.0f, 0.0f)))
        writeMeshLattice(entityId);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (!hasMesh)
            ImGui::SetTooltip("Assign a static mesh first.");
        else
            ImGui::SetTooltip("Conform to the mesh: one node per occupied surface cell of Target\n"
                              "Beam Length, beams to the 13 neighbouring cells, wheel submeshes\n"
                              "turned into hubs. Replaces the box extents and divisions.");
    }

    ImGui::BeginDisabled(!hasMesh && !hasLattice);
    if (ImGui::Button(hasLattice ? "Regenerate Box Lattice" : "Generate Box Lattice",
                      ImVec2(-1.0f, 0.0f)))
        writeCollisionAsset(entityId);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (hasLattice)
            ImGui::SetTooltip("Rewrite the assigned .veasset as a box from the current parameters.\n"
                              "This replaces a lattice generated from the mesh.");
        else if (!hasMesh)
            ImGui::SetTooltip("Assign a static mesh first.");
        else
            ImGui::SetTooltip("Bake the box parameters into <mesh>.softbody.veasset next to the mesh.");
    }

    if (hasLattice) {
        const std::string& path = ResourceManager::getPath<SoftBodyCollisionAsset>(comp->collisionAsset);
        if (!path.empty())
            ImGui::TextDisabled("%s", path.c_str());
    }
}

void PropertyPanel::drawStaticMeshComponent(uint32_t entityId, StaticMeshComponent* comp)
{
    const auto& props = ReflectionSystem::getProperties("StaticMeshComponent");

    if (!ImGui::CollapsingHeader("StaticMeshComponent", ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }

    // mesh handle
    for (const auto& prop : props) {
        if (prop.name == "static mesh") {
            drawProperty("StaticMeshComponent", comp, prop);
            break;
        }
    }

    // --- Static mesh thumbnail preview + selector ---
    float thumbSize = 128.0f;
    if (comp->staticMeshHandle.isValid()) {
        auto meshThumb = ThumbnailRenderer::getStaticMeshThumbnail(comp->staticMeshHandle);
        if (meshThumb) {
            ImTextureID texID = (ImTextureID)(uintptr_t)meshThumb->getRendererID();
            ImGui::Image(texID, ImVec2(thumbSize, thumbSize), ImVec2(0, 1), ImVec2(1, 0));
        } else {
            ImGui::Button("?", ImVec2(thumbSize, thumbSize));
        }
    } else {
        ImGui::BeginDisabled();
        ImGui::Button("Empty", ImVec2(thumbSize, thumbSize));
        ImGui::EndDisabled();
    }

    ImGui::SameLine();
    ImGui::BeginGroup();
    ImGui::Text("Static Mesh");

    if (AssetBrowser::ResourceCombo<StaticMesh>("##mesh_combo", comp->staticMeshHandle,
        [](AssetHandle h, float size) {
            auto thumb = ThumbnailRenderer::getStaticMeshThumbnail(h);
            if (thumb && thumb->getRendererID() != 0) {
                ImTextureID texID = (ImTextureID)(uintptr_t)thumb->getRendererID();
                ImGui::Image(texID, ImVec2(size, size), ImVec2(0, 1), ImVec2(1, 0));
            } else {
                ImGui::Button("?", ImVec2(size, size));
            }
        }, 32.0f))
    {
        // Mesh changed — clear submesh entries so they get re-lazied
        comp->submeshEntries.clear();
        ThumbnailRenderer::invalidateMesh(comp->staticMeshHandle);
    }

    ImGui::SameLine();
    if (ImGui::Button("Clear")) {
        comp->staticMeshHandle = AssetHandle();
        comp->submeshEntries.clear();
    }
    ImGui::EndGroup();

    // --- Collider from mesh bounds ---
    ImGui::Separator();
    const bool hasMesh = comp->staticMeshHandle.isValid();
    const bool hasCollider = m_sceneContext->getRegistry().has<RigidBodyComponent>(entityId);
    ImGui::BeginDisabled(!hasMesh);
    if (ImGui::Button(hasCollider ? "Fit Collider to Mesh" : "Add Collider from Mesh",
                      ImVec2(-1.0f, 0.0f))) {
        m_pendingFittedCollider = entityId;
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (!hasMesh)
            ImGui::SetTooltip("Assign a static mesh first.");
        else if (hasCollider)
            ImGui::SetTooltip("Refit the collider to the mesh bounds.\nSizes are baked from the current transform scale.");
        else
            ImGui::SetTooltip("Add a Box collider sized to the mesh bounds,\nscaled by the transform.");
    }

    // --- Rebuild a baked asset: weld, tangents, LOD ladder ---
    const std::string meshPath = hasMesh
        ? ResourceManager::getPath<StaticMesh>(comp->staticMeshHandle)
        : std::string();
    const bool isBakedMesh = utils::getExtension(meshPath) == ".veasset";
    ImGui::BeginDisabled(!isBakedMesh);
    if (ImGui::Button("Rebake Mesh Asset", ImVec2(-1.0f, 0.0f)))
        rebakeMeshAsset(entityId);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (!hasMesh)
            ImGui::SetTooltip("Assign a static mesh first.");
        else if (!isBakedMesh)
            ImGui::SetTooltip("Only a baked .veasset has a vertex buffer to rebuild;\n"
                              "import the source file first.");
        else
            ImGui::SetTooltip("Weld on position/UV/normal, re-derive tangents from the UVs\n"
                              "and re-bake the LOD ladder. Writes the asset back and reloads it.");
    }

    // Compact LOD2 into its own asset for soft-body skinning.
    ImGui::BeginDisabled(!isBakedMesh);
    if (ImGui::Button("Bake Deform Mesh (LOD2)", ImVec2(-1.0f, 0.0f)))
        bakeDeformMeshAsset(entityId);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (!isBakedMesh)
            ImGui::SetTooltip("Only a baked .veasset mesh can be compacted.");
        else
            ImGui::SetTooltip("Write <mesh>.deform.veasset from LOD2, keeping only the vertices\n"
                              "that level uses, then assign it. Soft bodies skin and upload\n"
                              "a fraction of the vertices.");
    }

    // Lazy-populate submesh entries from the loaded mesh.
    if (comp->submeshEntries.empty() && comp->staticMeshHandle.isValid()) {
        auto staticMesh = ResourceManager::get<StaticMesh>(comp->staticMeshHandle);
        if (staticMesh) {
            auto& subMeshes = staticMesh->getSubmeshes();
            for (auto& subMesh : subMeshes) {
                SubmeshEntry entry;
                entry.name = subMesh.name;
                entry.materialHandle = subMesh.materialHandle;
                comp->submeshEntries.push_back(entry);
            }
        }
    }

    // Single material (no submeshes).
    if (comp->submeshEntries.empty()) {
        for (const auto& prop : props) {
            if (prop.name == "material") {
                drawProperty("StaticMeshComponent", comp, prop);
                break;
            }
        }
        return;
    }

    // Multi-submesh UI.
    if (ImGui::TreeNode("Submeshes")) {
        for (size_t i = 0; i < comp->submeshEntries.size(); i++) {
            auto& entry = comp->submeshEntries[i];
            ImGui::PushID(static_cast<int>(i));

            if (ImGui::TreeNode(entry.name.c_str())) {
                auto mat = std::dynamic_pointer_cast<SingleMaterial>(ResourceManager::get<Material>(entry.materialHandle));
                if (mat) {
                    // Thumbnail preview.
                    auto matTexture = ThumbnailRenderer::getMaterialThumbnail(entry.materialHandle);
                    float imageSize = 128.0f;
                    ImTextureID texID = (ImTextureID)(matTexture->getRendererID());
                    ImGui::Image(texID, ImVec2(imageSize, imageSize));
                    ImGui::SameLine();

                    // Material selector combo.
                    if (AssetBrowser::ResourceCombo<Material>("##combo_material", entry.materialHandle,
                        [](AssetHandle h, float size) {
                            auto thumbnail = ThumbnailRenderer::getMaterialThumbnail(h);
                            if (thumbnail) {
                                ImTextureID thumbID = (ImTextureID)(thumbnail->getRendererID());
                                ImGui::Image(thumbID, ImVec2(size, size));
                            } else {
                                ImGui::Button("?", ImVec2(size, size));
                            }
                        }, 32.0f))
                    {
                    }

                    if (ImGui::Button("Open Editor")) {
                        if (m_onOpenMaterialEditor && entry.materialHandle.isValid()) {
                            m_onOpenMaterialEditor(entry.materialHandle);
                            VE_CORE_INFO_PRINT("Open Material path : %s",ResourceManager::getPath<Material>(entry.materialHandle));
                        }
                        else {
                            VE_CORE_WARN_PRINT("Material is unvalid");
                        }
                    }

                    ImGui::Separator();

                    drawTexturePropertyWidget("Albedo",   mat->albedoMapHandle, entry.materialHandle);
                    drawTexturePropertyWidget("Normal",   mat->normalMapHandle, entry.materialHandle);
                    drawTexturePropertyWidget("Metallic", mat->metallicMapHandle, entry.materialHandle);
                    drawTexturePropertyWidget("Roughness", mat->roughnessMapHandle, entry.materialHandle);
                    drawTexturePropertyWidget("AO",       mat->aoMapHandle, entry.materialHandle);
                } else {
                    ImGui::Text("No material assigned");
                }

                ImGui::TreePop();
            }

            ImGui::PopID();
        }
        ImGui::TreePop();
    }
}

// -----------------------------------------------------------------------
// Shared: texture selector (preview + search combo + clear)
// -----------------------------------------------------------------------
void PropertyPanel::drawTexturePropertyWidget(const std::string& label, AssetHandle& textureHandle, AssetHandle materialHandle) {
    
    ImGui::PushID(label.c_str());

    // Preview thumbnail.
    float imageSize = 64.0f;
    if (textureHandle.isValid()) {
        auto tex = ResourceManager::get<Texture2D>(textureHandle);
        AssetBrowser::DrawTextureThumbnail(tex, imageSize);
    } 
    else {
        ImGui::Button("Empty", ImVec2(imageSize, imageSize));
    }

    ImGui::SameLine();
    ImGui::BeginGroup();
    ImGui::Text("%s", label.c_str());

    // Searchable resource combo.
    // textureHandle is passed by reference, so ResourceCombo writes directly to it.
    if (AssetBrowser::ResourceCombo<Texture2D>("##combo", textureHandle, [](AssetHandle h, float size) {
            auto tex = ResourceManager::get<Texture2D>(h);
            if (tex && tex->getRendererID() != 0) {
                ImTextureID texID = (ImTextureID)(uintptr_t)tex->getRendererID();
                ImGui::Image(texID, ImVec2(size, size));
            } else {
                ImGui::Button("?", ImVec2(size, size));
            }
        }, 24.0f))
    {
        if (materialHandle.isValid()) {
            ThumbnailRenderer::invalidate(materialHandle);
        }
    }

    ImGui::SameLine();

    if (ImGui::Button("Clear")) {
        textureHandle = AssetHandle();
        if (materialHandle.isValid()) {
            ThumbnailRenderer::invalidate(materialHandle);
        }
    }

    ImGui::EndGroup();
    ImGui::PopID();
}

// -----------------------------------------------------------------------
// TerrainSystemComponent custom drawer
// -----------------------------------------------------------------------
void PropertyPanel::drawTerrainSystemComponent(TerrainSystemComponent* comp)
{
    if (!m_sceneContext)
        return;

    if (!ImGui::CollapsingHeader("TerrainSystemComponent", ImGuiTreeNodeFlags_DefaultOpen))
        return;

    // --- Shared source: noise graph (wins over a tile's own heightmap) ---
    // Edits are picked up by the per-frame build key, so no manual re-bake here.
    ImGui::Text("Noise Graph");
    AssetBrowser::ResourceCombo<NoiseGraphResource>("##sys_noisegraph_combo", comp->noiseGraphHandle,
        [](AssetHandle, float size) {
            ImGui::Button("?", ImVec2(size, size));
        }, 24.0f);
    ImGui::SameLine();
    if (ImGui::Button("Clear##sys_noisegraph"))
        comp->noiseGraphHandle = AssetHandle();
    ImGui::DragInt("Noise Resolution", &comp->noiseResolution, 1.0f, 16, 4096);

    // --- Shared material selector ---
    ImGui::Separator();
    ImGui::Text("Material");
    AssetBrowser::ResourceCombo<Material>("##sys_material_combo", comp->materialHandle,
        [](AssetHandle h, float size) {
            auto thumbnail = ThumbnailRenderer::getMaterialThumbnail(h);
            if (thumbnail) {
                ImTextureID thumbID = (ImTextureID)(thumbnail->getRendererID());
                ImGui::Image(thumbID, ImVec2(size, size));
            } else {
                ImGui::Button("?", ImVec2(size, size));
            }
        }, 24.0f);
    ImGui::SameLine();
    if (ImGui::Button("Clear##sys_material"))
        comp->materialHandle = AssetHandle();
    ImGui::Separator();

    // --- Material rule graph: bakes the layers' weights from terrain attributes ---
    // Terrain PCG, so it lives here rather than on the material. Clearing it returns
    // the material to its per-layer slope/height/noise rules.
    ImGui::Text("Material Rule Graph");
    AssetBrowser::ResourceCombo<TerrainRuleGraphResource>("##sys_rulegraph_combo", comp->ruleGraphHandle,
        [](AssetHandle, float size) {
            ImGui::Button("?", ImVec2(size, size));
        }, 24.0f);
    ImGui::SameLine();
    if (ImGui::Button("Clear##sys_rulegraph"))
        comp->ruleGraphHandle = AssetHandle();
    if (comp->ruleGraphHandle.isValid())
        ImGui::TextDisabled("Layers 1..3 take their weights from the graph.");
    ImGui::Separator();

    // The layer stack is authored in the material's own editor window, not here:
    // this inspector only selects the material and reports its state.
    auto layered = std::dynamic_pointer_cast<LayeredMaterial>(
        ResourceManager::get<Material>(comp->materialHandle));

    if (ImGui::Button(layered ? "Open Layer Editor" : "Open Material Editor", ImVec2(-1, 0))) {
        if (m_onOpenMaterialEditor && comp->materialHandle.isValid())
            m_onOpenMaterialEditor(comp->materialHandle);
    }

    // The 2D tile map is a whole-system view, so its entry point sits with the
    // other system-wide actions rather than on a single tile.
    if (ImGui::Button("Open Terrain Map", ImVec2(-1, 0))) {
        if (m_onOpenTerrainMap)
            m_onOpenTerrainMap();
    }

    // --- Material Layers ---
    ImGui::Separator();
    ImGui::Text("Material Layers");
    if (!layered) {
        ImGui::TextDisabled(comp->materialHandle.isValid()
            ? "Material is not layered; layers are ignored."
            : "Assign a Layered Material to blend surface layers.");
        ImGui::TextDisabled("Create one via File Browser > New > Layered Material.");
    }
    else {
        ImGui::Text("Layers (%d/%d)", (int)layered->layers.size(), kMaxMaterialLayers);
        if (layered->layers.empty())
            ImGui::TextDisabled("No layers yet; open the layer editor to add some.");
        if (AssetSaveRegistry::get().isDirty(ResourceManager::getPath<Material>(comp->materialHandle)))
            ImGui::TextDisabled("unsaved");
    }

    // --- Paint brush ---
    // Lives here rather than on a tile: the brush paints the whole terrain through
    // the system, and the layer palette reads the system's shared material.
    ImGui::Separator();
    if (m_onDrawTerrainBrush && m_sceneContext)
        m_onDrawTerrainBrush(*m_sceneContext);
    else
        ImGui::TextDisabled("Paint Texture unavailable.");

    // --- Shared world scale ---
    ImGui::Separator();
    ImGui::DragFloat("Tile Size", &comp->tileSize, 0.1f, 0.1f, 100.0f);
    ImGui::DragFloat("Height Scale", &comp->heightScale, 0.01f, 0.01f, 100.0f);

    // --- Shared quadtree LOD ---
    ImGui::Separator();
    ImGui::Text("LOD (Quadtree)");
    ImGui::DragInt("Max Depth", &comp->maxDepth, 1.0f, 1, 12);
    ImGui::DragInt("Chunk Segments", &comp->segments, 1.0f, 4, 64);
    ImGui::DragFloat("Detail", &comp->lodDetail, 0.5f, 1.0f, 128.0f);
    ImGui::DragFloat("Render Distance", &comp->renderDistance, 100.0f, 100.0f, 100000.0f);

    // --- Distance streaming ---
    // The streamer keeps the tiles near the rendering camera alive and drops the
    // rest, so the tile set follows the view rather than the scene.
    ImGui::Separator();
    ImGui::Text("Streaming");
    ImGui::Checkbox("Distance Streaming", &comp->bDistanceStreaming);
    ImGui::BeginDisabled(!comp->bDistanceStreaming);
    ImGui::DragInt("Stream Radius", &comp->streamRadiusTiles, 0.2f, 0, 32);
    ImGui::DragInt("Stream Unload Pad", &comp->streamUnloadPadTiles, 0.2f, 0, 8);
    ImGui::DragInt("Stream Build Budget", &comp->streamBuildBudget, 0.2f, 1, 16);
    ImGui::EndDisabled();

    if (comp->bDistanceStreaming && !comp->noiseGraphHandle.isValid()) {
        ImGui::TextDisabled("Needs a Noise Graph: a streamed tile carries no height map of its own.");
    }
    else if (comp->bDistanceStreaming) {
        // Per-texel: 44 B of vertex (position+uv+normal+tangent) plus ~32 B of
        // index -- the same estimate the tile builder's memory note uses.
        const int res = std::clamp(comp->noiseResolution, 16, 4096);
        const int side = 2 * comp->streamRadiusTiles + 1;
        const double tiles = (double)side * side;
        const double mb = tiles * (double)res * res * 76.0 / (1024.0 * 1024.0);
        ImGui::TextDisabled("%d x %d = %d tiles, ~%.0f MB of mesh", side, side, (int)tiles, mb);
    }

    ImGui::TextDisabled("These settings apply to every terrain tile in the scene.");
}

// -----------------------------------------------------------------------
// TerrainComponent custom drawer
// -----------------------------------------------------------------------
void PropertyPanel::drawTerrainComponent(uint32_t& entityId, TerrainComponent* comp)
{
    if (!ImGui::CollapsingHeader("TerrainComponent", ImGuiTreeNodeFlags_DefaultOpen)) {
        return;
    }

    // A tile has nothing to bake from without the scene's shared parameters, and
    // stays hidden until one exists. Creating the entity reallocates component
    // storage, so defer it a frame rather than building it under this pointer.
    TerrainSystemComponent* sys = m_sceneContext ? TerrainSubsystem(*m_sceneContext).system() : nullptr;
    if (!sys) {
        ImGui::TextDisabled("No Terrain System in this scene.");
        ImGui::TextDisabled("Terrain tiles stay hidden until one exists.");
        if (ImGui::Button("Create Terrain System", ImVec2(-1, 0)))
            m_pendingTileOp = PendingTileOp::EnsureSystem;
        return;
    }

    // --- Height Map selector (this tile's own source; the system's noise wins) ---
    float imageSize = 64.0f;
    if (comp->heightMapHandle.isValid()) {
        auto tex = ResourceManager::get<Texture2D>(comp->heightMapHandle);
        AssetBrowser::DrawTextureThumbnail(tex, imageSize);
    } else {
        ImGui::Button("Empty", ImVec2(imageSize, imageSize));
    }

    ImGui::SameLine();
    ImGui::BeginGroup();
    ImGui::Text("Height Map");

    if (AssetBrowser::ResourceCombo<Texture2D>("##heightmap_combo", comp->heightMapHandle,
        [](AssetHandle h, float size) {
            auto tex = ResourceManager::get<Texture2D>(h);
            if (tex && tex->getRendererID() != 0) {
                ImTextureID texID = (ImTextureID)(uintptr_t)tex->getRendererID();
                ImGui::Image(texID, ImVec2(size, size));
            } else {
                ImGui::Button("?", ImVec2(size, size));
            }
        }, 24.0f)) {
        applyTerrainSource(entityId, comp);
    }

    ImGui::SameLine();
    if (ImGui::Button("Clear##heightmap")) {
        comp->heightMapHandle = AssetHandle();
        comp->bDirty = true;
        // Fall back to the next source: system noise graph, else the flat surface.
        if (m_sceneContext)
            TerrainTile(*m_sceneContext, entityId).ensureBuilt();
    }
    ImGui::EndGroup();

    ImGui::Separator();
    ImGui::TextDisabled("Source, material, tile scale and LOD live on the Terrain System.");

    if (m_sceneContext)
        drawTerrainTiles(entityId, comp);

    // --- Dirty indicator ---
    if (comp->bDirty && (comp->heightMapHandle.isValid() || sys->noiseGraphHandle.isValid())) {
        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.0f, 1.0f), "Mesh needs regeneration");
    }

    // --- Generate button ---
    ImGui::Separator();
    bool canGenerate = comp->heightMapHandle.isValid() || sys->noiseGraphHandle.isValid();
    if (!canGenerate) {
        ImGui::BeginDisabled();
    }
    if (ImGui::Button("Generate Terrain", ImVec2(-1, 0))) {
        // Route through ensureBuilt so the noise > heightmap > flat priority is the
        // single decision point; mark dirty to force the rebuild.
        comp->bDirty = true;
        TerrainTile(*m_sceneContext, entityId).ensureBuilt();
    }
    if (!canGenerate) {
        ImGui::EndDisabled();
    }

    // --- Preview thumbnail of generated mesh ---
    if (comp->mesh && !comp->bDirty) {
        ImGui::Separator();
        ImGui::Text("Generated Mesh Preview");

        ImGui::Text("Vertices: %u", comp->mesh->getVertexCount());
        ImGui::Text("Indices: %u", comp->mesh->getIndexCount());

        auto thumb = ThumbnailRenderer::getStaticMeshThumbnail(comp->mesh);
        if (thumb) {
            float thumbSize = 128.0f;
            ImTextureID texID = (ImTextureID)(uintptr_t)thumb->getRendererID();
            ImGui::Image(texID, ImVec2(thumbSize, thumbSize), ImVec2(0, 1), ImVec2(1, 0));
        }
    }
}

// -----------------------------------------------------------------------
// Terrain tile grid
// -----------------------------------------------------------------------
void PropertyPanel::applyTerrainSource(uint32_t entityId, TerrainComponent* comp)
{
    if (!m_sceneContext)
        return;

    // Bake first so the tile finally has an extent, then reconcile its grid
    // coordinate with the transform and bake again: a noise tile that moved
    // re-samples from its new origin instead of staying on the old one.
    comp->bDirty = true;
    TerrainTile tile(*m_sceneContext, entityId);
    tile.ensureBuilt();

    tile.snapToGrid();
    tile.ensureBuilt();
}

void PropertyPanel::drawTerrainTiles(uint32_t& entityId, TerrainComponent* comp)
{
    ImGui::Separator();
    ImGui::Text("Terrain Tiles");

    Scene& scene = *m_sceneContext;
    TerrainSystemComponent* sys = TerrainSubsystem(scene).system();
    if (!sys)
        return;

    const float tileSize = TerrainTile::tileWorldSize(*comp, *sys);
    ImGui::TextDisabled("Tile World Size  %.2f m", tileSize);
    if (tileSize <= 0.0f) {
        ImGui::TextDisabled("Assign a height map or noise graph to place this tile on the grid.");
        return;
    }

    int coord[2] = { comp->tileCoord.x, comp->tileCoord.y };
    ImGui::SetNextItemWidth(150.0f);
    if (ImGui::DragInt2("##tileCoord", coord, 0.5f))
        TerrainTile(scene, entityId).setCoord(glm::ivec2(coord[0], coord[1]));
    ImGui::SameLine();
    ImGui::TextUnformatted("Coord");

    // A slot is whatever occupies the grid cell one step away, since neighbours
    // are looked up by coordinate rather than stored. Filled slots jump there,
    // empty ones create a tile that shares this scene's terrain system settings.
    const TerrainSubsystem::TileDir kDirs[4] = {
        TerrainSubsystem::TileDir::Left, TerrainSubsystem::TileDir::Right,
        TerrainSubsystem::TileDir::Up, TerrainSubsystem::TileDir::Down };
    const char* kDirNames[4] = { "Left", "Right", "Up", "Down" };

    TerrainSubsystem terrain(scene);
    for (int i = 0; i < 4; ++i) {
        const glm::ivec2 target = comp->tileCoord + TerrainSubsystem::tileStep(kDirs[i]);
        const uint32_t neighbour = terrain.findTile(target);

        ImGui::PushID(i);
        ImGui::TextUnformatted(kDirNames[i]);
        ImGui::SameLine(70.0f);

        if (neighbour != UINT32_MAX) {
            if (ImGui::SmallButton("Go"))
                entityId = neighbour;
            if (ImGui::IsItemHovered()) {
                const float neighbourSize =
                    TerrainTile::tileWorldSize(scene.getComponent<TerrainComponent>(neighbour), *sys);
                if (neighbourSize != tileSize)
                    ImGui::SetTooltip("Tile at (%d, %d)\nTile size differs: %.2f m, so the grid "
                        "will not line up", target.x, target.y, neighbourSize);
                else
                    ImGui::SetTooltip("Go to the tile at (%d, %d)", target.x, target.y);
            }
        } else {
            if (ImGui::SmallButton("Add")) {
                m_pendingTileOp = PendingTileOp::Add;
                m_pendingTileCoord = target;
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Add a tile at (%d, %d)", target.x, target.y);
        }
        ImGui::PopID();
    }

    if (ImGui::Button("Remove Tile")) {
        m_pendingTileOp = PendingTileOp::Remove;
        m_pendingTileCoord = comp->tileCoord;
    }
    ImGui::SameLine();
    if (ImGui::Button("Snap to Grid"))
        TerrainTile(scene, entityId).snapToGrid();
}

} // namespace ve
