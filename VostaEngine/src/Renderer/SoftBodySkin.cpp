#include "vepch.h"
#include "SoftBodySkin.h"

#include "Asset/StaticMeshImporter.h"
#include "Asset/Utils.h"
#include "Core/AssetConfig.h"
#include "Core/JobSystem.h"
#include "Core/Log.h"
#include "Core/ResourceManager.h"
#include "Scene/Components.h"
#include "Scene/EntityRegistry.h"

#include "meshoptimizer.h"

#include <gtc/matrix_transform.hpp>
#include <gtc/quaternion.hpp>
#include <matrix.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <numeric>
#include <unordered_map>
#include <unordered_set>

namespace ve {

	namespace {

		constexpr int kWeightsPerVertex = 4;
		// More candidates than weights: the four nearest nodes of a vertex on a
		// lattice face are coplanar, so the affine solve needs a wider set to
		// find four that actually span a tetrahedron.
		constexpr int kWeightCandidates = 8;
		// Polar decomposition iteration count. It converges quadratically, so a
		// handful of passes is exact to float precision for the distortions a
		// car frame sees.
		constexpr int kPolarIterations = 6;
		// A failed asset resolve is retried at this cadence rather than every
		// frame: a missing file would otherwise be re-imported 60 times a second.
		constexpr uint32_t kLoadRetryFrames = 60;
		// Vertices per skinning chunk, i.e. per job handed to the pool.
		constexpr size_t kSkinChunk = 4096;
		// Lattice motion below this leaves the skinned buffer alone: a parked car
		// costs no skin work and no upload.
		constexpr double kRestEpsilon = 1e-4;

		// Transform that maps the visual mesh's local space into world space at
		// the bind pose. Mirrors how the lattice is generated in
		// SoftBodySystem::initialize: world = position + rotation * (scale * local).
		glm::dmat4 bindMatrix(const SoftBodyComponent& body) {
			glm::dmat4 m = glm::dmat4(1.0);
			m = glm::translate(m, glm::dvec3(body.bindPosition));
			m = m * glm::dmat4(glm::mat4_cast(body.bindRotation));
			m = glm::scale(m, glm::dvec3(body.bindScale));
			return m;
		}

		// Rotation part of an arbitrary 3x3, by iterating R <- 1/2 (R + R^-T).
		// That fixed point is exactly the orthogonal factor of the polar
		// decomposition. A singular or reflected input (no usable rotation) falls
		// back to identity, which leaves the affected nodes rigid.
		glm::dmat3 extractRotation(glm::dmat3 a) {
			if (!(std::fabs(glm::determinant(a)) > 1e-12))
				return glm::dmat3(1.0);
			for (int i = 0; i < kPolarIterations; ++i) {
				const double determinant = glm::determinant(a);
				if (!(std::fabs(determinant) > 1e-12))
					return glm::dmat3(1.0);
				a = 0.5 * (a + glm::transpose(glm::inverse(a)));
			}
			return glm::determinant(a) < 0.0 ? glm::dmat3(1.0) : a;
		}

		// Weights that reproduce the vertex position exactly:
		//   sum(w) = 1 ,  sum(w_j * x_j) = p
		// Four nodes, four unknowns. Under a rigid transform such weights give a
		// rigidly transformed vertex (no shrink); plain inverse-distance blends
		// do not. Solved in coordinates relative to the first node so the 4x4
		// stays well conditioned for planet-scale positions.
		bool solveAffineWeights(const std::array<glm::dvec3, kWeightsPerVertex>& nodes,
								const glm::dvec3& point,
								std::array<float, kWeightsPerVertex>& outWeights) {
			const glm::dvec3 origin = nodes[0];
			glm::dmat4 system(0.0);
			for (int j = 0; j < kWeightsPerVertex; ++j) {
				const glm::dvec3 delta = nodes[j] - origin;
				system[j][0] = 1.0;
				system[j][1] = delta.x;
				system[j][2] = delta.y;
				system[j][3] = delta.z;
			}
			if (!(std::fabs(glm::determinant(system)) > 1e-18))
				return false;

			const glm::dvec3 q = point - origin;
			const glm::dvec4 solved =
				glm::inverse(system) * glm::dvec4(1.0, q.x, q.y, q.z);
			for (int j = 0; j < kWeightsPerVertex; ++j) {
				// A vertex far outside the tetrahedron extrapolates the weights;
				// outside this band the affine solution is not trustworthy.
				if (!std::isfinite(solved[j]) || solved[j] < -0.25 || solved[j] > 1.25)
					return false;
				outWeights[j] = static_cast<float>(solved[j]);
			}
			return true;
		}

		void inverseDistanceWeights(const std::array<glm::dvec3, kWeightsPerVertex>& nodes,
									const glm::dvec3& point,
									std::array<float, kWeightsPerVertex>& outWeights) {
			double total = 0.0;
			double raw[kWeightsPerVertex] = { 0.0, 0.0, 0.0, 0.0 };
			for (int j = 0; j < kWeightsPerVertex; ++j) {
				raw[j] = 1.0 / (glm::length(point - nodes[j]) + 1e-3);
				total += raw[j];
			}
			for (int j = 0; j < kWeightsPerVertex; ++j)
				outWeights[j] = total > 0.0 ? static_cast<float>(raw[j] / total) : 0.25f;
		}

		// "wheel, engine" -> {"wheel","engine"}. Case-insensitive, blanks dropped.
		std::vector<std::string> parseKeywords(const std::string& list) {
			std::vector<std::string> out;
			size_t start = 0;
			while (start <= list.size()) {
				const size_t comma = list.find(',', start);
				const size_t end = comma == std::string::npos ? list.size() : comma;
				std::string word;
				for (size_t i = start; i < end; ++i) {
					const unsigned char c = static_cast<unsigned char>(list[i]);
					if (!std::isspace(c))
						word.push_back(static_cast<char>(std::tolower(c)));
				}
				if (!word.empty())
					out.push_back(std::move(word));
				if (comma == std::string::npos)
					break;
				start = comma + 1;
			}
			return out;
		}

		std::string lowered(const std::string& text) {
			std::string out(text);
			for (char& c : out)
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			return out;
		}

		// LOD0 of a submesh, whether or not it was ever baked with a ladder.
		LodRange lod0Range(const SubMeshResource& sub) {
			if (!sub.lods.empty())
				return sub.lods[0];
			return LodRange{ sub.firstIndex, sub.indexCount, 0.0f };
		}

		// The four nearest nodes around a point, blended by inverse distance.
		// Rigid parts only need a convex blend of nodes close to their pivot; the
		// affine solve the per-vertex binding uses is overkill and can extrapolate.
		void bindPointToNodes(const std::vector<glm::dvec3>& localNodes,
							  const glm::dvec3& point,
							  std::array<uint32_t, kWeightsPerVertex>& outNodes,
							  std::array<float, kWeightsPerVertex>& outWeights) {
			std::array<uint32_t, kWeightsPerVertex> index{};
			std::array<double, kWeightsPerVertex> distance;
			distance.fill(std::numeric_limits<double>::max());
			for (size_t i = 0; i < localNodes.size(); ++i) {
				const glm::dvec3 delta = localNodes[i] - point;
				const double squared = glm::dot(delta, delta);
				if (squared >= distance[kWeightsPerVertex - 1])
					continue;
				for (int slot = 0; slot < kWeightsPerVertex; ++slot) {
					if (squared < distance[slot]) {
						for (int move = kWeightsPerVertex - 1; move > slot; --move) {
							distance[move] = distance[move - 1];
							index[move] = index[move - 1];
						}
						distance[slot] = squared;
						index[slot] = static_cast<uint32_t>(i);
						break;
					}
				}
			}

			std::array<glm::dvec3, kWeightsPerVertex> nodes{};
			for (int j = 0; j < kWeightsPerVertex; ++j)
				nodes[j] = localNodes[index[j]];
			inverseDistanceWeights(nodes, point, outWeights);
			outNodes = index;
		}

		// dmat3 -> mat3 for the per-frame float kernel.
		glm::mat3 toMat3f(const glm::dmat3& m) {
			return glm::mat3(glm::vec3(m[0]), glm::vec3(m[1]), glm::vec3(m[2]));
		}

	}

	void SoftBodySkin::collect(EntityRegistry& registry, RenderContext& ctx) {
		m_seen.clear();

		for (uint32_t entityId :
			 registry.group<SoftBodyComponent, TransformComponent, StaticMeshComponent>()) {
			SoftBodyComponent& body = registry.get<SoftBodyComponent>(entityId);
			// Not simulated yet (editor preview, or the solver has not stepped):
			// the generic mesh collector draws the rest mesh as usual.
			if (!body.simulated || body.nodes.empty() || body.beams.empty())
				continue;

			StaticMeshComponent& meshComp = registry.get<StaticMeshComponent>(entityId);
			if (!meshComp.staticMeshHandle.isValid())
				continue;

			Body& entry = m_bodies[entityId];
			// Kept even when the build fails: the retry throttle and the loaded
			// rest resource live on the entry, and pruning would reset both.
			m_seen.push_back(entityId);

			const bool sourceChanged = entry.meshHandle != meshComp.staticMeshHandle;
			const bool topologyChanged = entry.topologyKey != body.builtTopologyKey ||
										 entry.nodeCount != body.nodes.size();
			const bool keywordsChanged = entry.keywords != body.rigidSubmeshKeywords;
			// A moved entity re-initialises the lattice at its new pose without
			// changing the topology key, so the baked bind has to be compared.
			const glm::quat& a = entry.bindRotation;
			const glm::quat& b = body.bindRotation;
			const bool bindChanged = entry.bindPosition != body.bindPosition ||
									 entry.bindScale != body.bindScale ||
									 a.x != b.x || a.y != b.y || a.z != b.z || a.w != b.w;
			if (!entry.ready || sourceChanged || topologyChanged || keywordsChanged ||
				bindChanged) {
				if (sourceChanged)
					entry = Body{};
				if (!build(entry, body, meshComp, ctx.frameIndex))
					continue;
			}

			skinAndEmit(entry, body, meshComp, ctx);
		}

		for (auto it = m_bodies.begin(); it != m_bodies.end();) {
			if (std::find(m_seen.begin(), m_seen.end(), it->first) == m_seen.end())
				it = m_bodies.erase(it);
			else
				++it;
		}
	}

	bool SoftBodySkin::owns(uint32_t entityId) const {
		const auto it = m_bodies.find(entityId);
		return it != m_bodies.end() && it->second.ready;
	}

	std::shared_ptr<const SoftBodySkin::Binding> SoftBodySkin::bindingFor(
		const std::string& meshPath, uint64_t topologyKey,
		const Ref<StaticMeshResource>& geometry, const SoftBodyComponent& body,
		const glm::dmat4& bind) {
		// What actually changes the solve: the mesh, the lattice (topologyKey folds
		// in the assigned asset's revision) and the counts the mesh was read with.
		struct Key {
			std::string meshPath;
			uint64_t topologyKey = 0;
			uint32_t vertexCount = 0;
			uint32_t indexCount = 0;
			bool operator==(const Key& other) const {
				return topologyKey == other.topologyKey &&
					   vertexCount == other.vertexCount &&
					   indexCount == other.indexCount &&
					   meshPath == other.meshPath;
			}
		};
		struct KeyHash {
			size_t operator()(const Key& key) const {
				size_t h = std::hash<std::string>{}(key.meshPath);
				const auto mix = [&h](uint64_t v) {
					h ^= static_cast<size_t>(v) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
				};
				mix(key.topologyKey);
				mix(key.vertexCount);
				mix(key.indexCount);
				return h;
			}
		};
		static std::unordered_map<Key, std::shared_ptr<const Binding>, KeyHash> cache;

		const size_t vertexCount = geometry ? geometry->vertexBuffer.size() : 0;
		const size_t nodeCount = body.nodes.size();
		if (vertexCount == 0 || nodeCount == 0)
			return nullptr;

		const Key key{ meshPath, topologyKey,
					   static_cast<uint32_t>(vertexCount),
					   static_cast<uint32_t>(geometry->indexBuffer.size()) };
		const auto cached = cache.find(key);
		if (cached != cache.end())
			return cached->second;

		auto binding = std::make_shared<Binding>();
		binding->nodes.resize(vertexCount);
		binding->weights.resize(vertexCount);

		// Both sides of the search in the mesh's own frame, so the solve depends
		// on the asset only. The weights are invariant under any affine change of
		// frame, so this matches the world-space solve while taking the body's
		// placement (and its bind pose) out of the equation.
		const glm::dmat4 toLocal = glm::inverse(bind);
		std::vector<glm::dvec3> localNodes(nodeCount);
		for (size_t i = 0; i < nodeCount; ++i)
			localNodes[i] = glm::dvec3(
				toLocal * glm::dvec4(glm::dvec3(body.nodes[i].restPosition), 1.0));

		for (size_t v = 0; v < vertexCount; ++v) {
			const glm::dvec3 p = glm::dvec3(geometry->vertexBuffer[v].position);

			// Nearest nodes at rest. More candidates than weights, because the
			// four nearest on a lattice face are coplanar and make the affine
			// solve singular -- a wider candidate set lets the tetrahedron grow
			// out of the plane. Most nodes lose against the current eighth
			// candidate, so that comparison runs before the insertion sort.
			std::array<uint32_t, kWeightCandidates> candidateIndex{};
			std::array<double, kWeightCandidates> candidateDistance;
			candidateDistance.fill(std::numeric_limits<double>::max());
			for (size_t i = 0; i < nodeCount; ++i) {
				const glm::dvec3 delta = localNodes[i] - p;
				const double distance = glm::dot(delta, delta);
				if (distance >= candidateDistance[kWeightCandidates - 1])
					continue;
				for (int slot = 0; slot < kWeightCandidates; ++slot) {
					if (distance < candidateDistance[slot]) {
						for (int move = kWeightCandidates - 1; move > slot; --move) {
							candidateDistance[move] = candidateDistance[move - 1];
							candidateIndex[move] = candidateIndex[move - 1];
						}
						candidateDistance[slot] = distance;
						candidateIndex[slot] = static_cast<uint32_t>(i);
						break;
					}
				}
			}

			// Greedy pick: take the nearest, then only candidates that raise the
			// dimension (not coincident / collinear / coplanar), so the four
			// nodes span a real tetrahedron.
			std::array<uint32_t, kWeightsPerVertex> nearest{};
			std::array<glm::dvec3, kWeightsPerVertex> nodes{};
			int chosen = 0;
			for (int c = 0; c < kWeightCandidates && chosen < kWeightsPerVertex; ++c) {
				const uint32_t nodeIndex = candidateIndex[c];
				const glm::dvec3 candidate = localNodes[nodeIndex];
				if (chosen == 1 &&
					glm::length(candidate - nodes[0]) < 1e-4)
					continue;
				if (chosen == 2 &&
					glm::length(glm::cross(nodes[1] - nodes[0], candidate - nodes[0])) < 1e-6)
					continue;
				if (chosen == 3 &&
					std::fabs(glm::dot(nodes[2] - nodes[0],
						glm::cross(nodes[1] - nodes[0], candidate - nodes[0]))) < 1e-6)
					continue;
				nearest[chosen] = nodeIndex;
				nodes[chosen] = candidate;
				++chosen;
			}

			std::array<float, kWeightsPerVertex> weights{};
			if (chosen < kWeightsPerVertex || !solveAffineWeights(nodes, p, weights)) {
				// Degenerate lattice around this vertex: fall back to the plain
				// nearest four with inverse-distance weights.
				for (int j = 0; j < kWeightsPerVertex; ++j) {
					nearest[j] = candidateIndex[j];
					nodes[j] = localNodes[candidateIndex[j]];
				}
				inverseDistanceWeights(nodes, p, weights);
			}

			binding->nodes[v] = nearest;
			binding->weights[v] = weights;
		}

		cache.emplace(key, binding);
		return binding;
	}

	SoftBodySkin::MeshSplit SoftBodySkin::splitMesh(
		const StaticMeshResource& source, const std::string& keywords,
		const glm::dmat4& bind, const glm::dmat3& bindRotation) {
		MeshSplit split;
		const std::vector<std::string> words = parseKeywords(keywords);
		if (words.empty())
			return split;

		std::vector<uint32_t> flexSubs;
		std::vector<uint32_t> rigidSubs;
		for (uint32_t i = 0; i < source.subMeshes.size(); ++i) {
			const std::string name = lowered(source.subMeshes[i].name);
			const bool rigid = std::any_of(words.begin(), words.end(),
				[&name](const std::string& word) {
					return name.find(word) != std::string::npos;
				});
			(rigid ? rigidSubs : flexSubs).push_back(i);
		}
		// Nothing matched: the caller skins the source mesh whole.
		if (rigidSubs.empty())
			return split;

		split.splitDone = true;

		// Skinned remainder: the LOD0 indices of every unmatched submesh,
		// compacted so the rewritten buffer carries only vertices it moves.
		if (!flexSubs.empty()) {
			std::vector<uint32_t> indices;
			for (uint32_t sourceIndex : flexSubs) {
				const LodRange range = lod0Range(source.subMeshes[sourceIndex]);
				for (uint32_t k = 0; k < range.indexCount; ++k)
					indices.push_back(static_cast<uint32_t>(
						source.indexBuffer[range.firstIndex + k]));
			}

			std::vector<uint32_t> remap(source.vertexBuffer.size());
			const size_t used = meshopt_generateVertexRemap(
				remap.data(), indices.data(), indices.size(),
				source.vertexBuffer.data(), source.vertexBuffer.size(), sizeof(Vertex));
			meshopt_remapIndexBuffer(indices.data(), indices.data(), indices.size(),
									 remap.data());

			split.flex = CreateRef<StaticMeshResource>();
			split.flex->vertexBuffer.resize(used);
			meshopt_remapVertexBuffer(split.flex->vertexBuffer.data(),
									  source.vertexBuffer.data(),
									  source.vertexBuffer.size(), sizeof(Vertex),
									  remap.data());

			uint32_t cursor = 0;
			for (uint32_t sourceIndex : flexSubs) {
				const SubMeshResource& from = source.subMeshes[sourceIndex];
				const LodRange range = lod0Range(from);
				SubMeshResource to;
				to.name = from.name;
				to.firstIndex = cursor;
				to.indexCount = range.indexCount;
				to.materialHandle = from.materialHandle;
				to.materialPath = from.materialPath;
				to.lods.push_back(LodRange{ cursor, range.indexCount, 0.0f });
				split.flex->subMeshes.push_back(std::move(to));
				split.flexSourceSubmesh.push_back(sourceIndex);
				cursor += range.indexCount;
			}
			split.flex->indexBuffer.assign(indices.begin(), indices.end());
		}

		// Rigid islands: submeshes of one object share vertices, so a union-find
		// over the LOD0 indices groups them into parts that move as one. Each part
		// is baked around its own pivot, so drawing it only needs a rotation and a
		// world pivot -- no per-vertex work at all.
		std::vector<uint32_t> parent(rigidSubs.size());
		std::iota(parent.begin(), parent.end(), 0u);
		auto findRoot = [&parent](uint32_t x) {
			while (parent[x] != x) {
				parent[x] = parent[parent[x]];
				x = parent[x];
			}
			return x;
		};
		std::unordered_map<uint32_t, uint32_t> firstUser;
		for (uint32_t local = 0; local < rigidSubs.size(); ++local) {
			const LodRange range = lod0Range(source.subMeshes[rigidSubs[local]]);
			for (uint32_t k = 0; k < range.indexCount; ++k) {
				const uint32_t vertex = static_cast<uint32_t>(
					source.indexBuffer[range.firstIndex + k]);
				const auto inserted = firstUser.emplace(vertex, local);
				if (!inserted.second) {
					const uint32_t a = findRoot(inserted.first->second);
					const uint32_t b = findRoot(local);
					if (a != b)
						parent[b] = a;
				}
			}
		}

		std::vector<uint32_t> islandOf(rigidSubs.size());
		for (uint32_t local = 0; local < rigidSubs.size(); ++local)
			islandOf[local] = findRoot(local);

		split.rigid = CreateRef<StaticMeshResource>();
		for (uint32_t local = 0; local < rigidSubs.size(); ++local) {
			// One visit per island, at its representative.
			if (islandOf[local] != local)
				continue;

			std::vector<uint32_t> members;
			for (uint32_t other = 0; other < rigidSubs.size(); ++other) {
				if (islandOf[other] == local)
					members.push_back(other);
			}

			// Unique source vertices of the island, in first-seen order.
			std::vector<uint32_t> sourceVerts;
			std::unordered_map<uint32_t, uint32_t> localOf;
			for (uint32_t member : members) {
				const LodRange range = lod0Range(source.subMeshes[rigidSubs[member]]);
				for (uint32_t k = 0; k < range.indexCount; ++k) {
					const uint32_t vertex = static_cast<uint32_t>(
						source.indexBuffer[range.firstIndex + k]);
					if (localOf.emplace(vertex,
										static_cast<uint32_t>(sourceVerts.size())).second)
						sourceVerts.push_back(vertex);
				}
			}

			// Pivot: mean of the island's bind vertices, so the baked coordinates
			// stay small no matter where on the planet the car sits.
			glm::dvec3 pivot(0.0);
			for (uint32_t vertex : sourceVerts)
				pivot += glm::dvec3(bind * glm::dvec4(
					glm::dvec3(source.vertexBuffer[vertex].position), 1.0));
			pivot /= static_cast<double>(sourceVerts.size());

			RigidPart part;
			part.pivot = pivot;
			const uint32_t vertexBase =
				static_cast<uint32_t>(split.rigid->vertexBuffer.size());
			double radius = 0.0;
			for (uint32_t vertex : sourceVerts) {
				const Vertex& from = source.vertexBuffer[vertex];
				const glm::dvec3 offset =
					glm::dvec3(bind * glm::dvec4(glm::dvec3(from.position), 1.0)) - pivot;
				radius = (std::max)(radius, glm::length(offset));

				Vertex to;
				to.position = glm::vec3(offset);
				to.uv = from.uv;
				to.normal = glm::vec3(bindRotation * glm::dvec3(from.normal));
				to.tangent = glm::vec3(bindRotation * glm::dvec3(from.tangent));
				split.rigid->vertexBuffer.push_back(to);
			}
			part.radius = static_cast<float>(radius);

			for (uint32_t member : members) {
				const SubMeshResource& from = source.subMeshes[rigidSubs[member]];
				const LodRange range = lod0Range(from);
				const uint32_t firstIndex =
					static_cast<uint32_t>(split.rigid->indexBuffer.size());
				for (uint32_t k = 0; k < range.indexCount; ++k) {
					const uint32_t vertex = static_cast<uint32_t>(
						source.indexBuffer[range.firstIndex + k]);
					split.rigid->indexBuffer.push_back(
						static_cast<int>(vertexBase + localOf[vertex]));
				}

				SubMeshResource to;
				to.name = from.name;
				to.firstIndex = firstIndex;
				to.indexCount = range.indexCount;
				to.materialHandle = from.materialHandle;
				to.materialPath = from.materialPath;
				to.lods.push_back(LodRange{ firstIndex, range.indexCount, 0.0f });
				part.submeshes.emplace_back(
					static_cast<uint32_t>(split.rigid->subMeshes.size()),
					rigidSubs[member]);
				split.rigid->subMeshes.push_back(std::move(to));
			}

			split.parts.push_back(std::move(part));
		}

		return split;
	}

	void SoftBodySkin::buildSkinVertices(Body& entry, const SoftBodyComponent& body,
										 const glm::dmat4& bind) {
		const auto& vertices = entry.flexResource->vertexBuffer;
		const auto& nodes = entry.binding->nodes;
		const auto& weights = entry.binding->weights;
		const glm::dmat3 bindRotation =
			glm::dmat3(glm::mat4_cast(glm::normalize(body.bindRotation)));

		entry.skinVertices.resize(vertices.size());
		entry.skinned.resize(vertices.size());
		for (size_t v = 0; v < vertices.size(); ++v) {
			const Vertex& source = vertices[v];
			const glm::dvec3 p0 =
				glm::dvec3(bind * glm::dvec4(glm::dvec3(source.position), 1.0));

			// The bind offset is weight-scaled once here, so the per-frame kernel
			// only needs a matrix-vector product and an add per influence.
			SkinVertex& skin = entry.skinVertices[v];
			skin.nodes = nodes[v];
			skin.weights = weights[v];
			for (int k = 0; k < kWeightsPerVertex; ++k) {
				const double weight = static_cast<double>(weights[v][k]);
				const glm::dvec3 rest =
					glm::dvec3(body.nodes[nodes[v][k]].restPosition);
				skin.offset[k] = glm::vec3(weight * (p0 - rest));
			}
			skin.normal = glm::vec3(bindRotation * glm::dvec3(source.normal));
			skin.tangent = glm::vec3(bindRotation * glm::dvec3(source.tangent));

			entry.skinned[v].uv = source.uv;
		}
	}

	void SoftBodySkin::bindRigidParts(Body& entry, const SoftBodyComponent& body,
									  const glm::dmat4& bind) {
		if (entry.rigidParts.empty())
			return;
		const glm::dmat4 toLocal = glm::inverse(bind);
		std::vector<glm::dvec3> localNodes(body.nodes.size());
		for (size_t i = 0; i < body.nodes.size(); ++i)
			localNodes[i] = glm::dvec3(
				toLocal * glm::dvec4(glm::dvec3(body.nodes[i].restPosition), 1.0));

		const bool hasWheels = !body.wheels.empty();
		const double wheelRadius = (std::max)(static_cast<double>(body.wheelRadius), 0.02);

		for (RigidPart& part : entry.rigidParts) {
			bindPointToNodes(localNodes,
							 glm::dvec3(toLocal * glm::dvec4(part.pivot, 1.0)),
							 part.nodes, part.weights);

			part.wheel = -1;
		}
		if (!hasWheels)
			return;

		// The tyre is the largest island centred on a wheel hub; its pivot is the
		// axle the mesh was modelled around, which is where the wheel turns.
		entry.wheelAnchors.assign(body.wheels.size(), WheelAnchor{});
		const double searchRadius =
			wheelRadius + (std::max)(static_cast<double>(body.suspensionRest), 0.02);
		for (const RigidPart& part : entry.rigidParts) {
			const double size = static_cast<double>(part.radius);
			if (size < wheelRadius * 0.65 || size > wheelRadius * 1.6)
				continue;
			int best = -1;
			double bestDistance = 0.0;
			for (size_t w = 0; w < body.wheels.size(); ++w) {
				const double distance =
					glm::length(part.pivot - glm::dvec3(body.wheels[w].bindCenter));
				if (distance > searchRadius)
					continue;
				if (best < 0 || distance < bestDistance) {
					best = static_cast<int>(w);
					bestDistance = distance;
				}
			}
			if (best < 0)
				continue;
			WheelAnchor& anchor = entry.wheelAnchors[static_cast<size_t>(best)];
			if (!anchor.valid || part.radius > anchor.radius) {
				anchor.center = part.pivot;
				anchor.radius = part.radius;
				anchor.valid = true;
			}
		}

		// Everything coaxial with a tyre turns with it, the brake disc included; a
		// caliper sits off the axle and keeps following the lattice.
		const double coaxialRadius = wheelRadius * 0.28;
		for (RigidPart& part : entry.rigidParts) {
			if (static_cast<double>(part.radius) > wheelRadius * 1.6)
				continue;
			int best = -1;
			double bestDistance = 0.0;
			for (size_t w = 0; w < body.wheels.size(); ++w) {
				const WheelAnchor& anchor = entry.wheelAnchors[w];
				const glm::dvec3 center =
					anchor.valid ? anchor.center : glm::dvec3(body.wheels[w].bindCenter);
				const double distance = glm::length(part.pivot - center);
				if (distance > coaxialRadius)
					continue;
				if (best < 0 || distance < bestDistance) {
					best = static_cast<int>(w);
					bestDistance = distance;
				}
			}
			part.wheel = best;
		}
	}

	bool SoftBodySkin::build(Body& entry, const SoftBodyComponent& body,
							 const StaticMeshComponent& meshComp, uint32_t frame) {
		entry.ready = false;
		if (frame < entry.retryFrame)
			return false;

		const size_t nodeCount = body.nodes.size();

		// CPU rest geometry. ResourceManager keeps the uploaded mesh, not the
		// resource, so reload from the path the component was authored with.
		const std::string& path =
			ResourceManager::getStorage<StaticMesh>().getPath(meshComp.staticMeshHandle);
		if (path.empty()) {
			entry.retryFrame = frame + kLoadRetryFrames;
			return false;
		}
		if (!entry.resource) {
			const std::string absolute = toAbsolute(path);
			entry.resource = utils::getExtension(absolute) == ".veasset"
				? StaticMesh::load(absolute)
				: StaticMeshImporter::importFromFile(absolute);
			if (!entry.resource || entry.resource->vertexBuffer.empty() ||
				entry.resource->indexBuffer.empty()) {
				entry.resource.reset();
				entry.retryFrame = frame + kLoadRetryFrames;
				VE_CORE_WARN_PRINT("SoftBodySkin: cannot load rest geometry for '%.*s'",
								   static_cast<int>(path.size()), path.c_str());
				return false;
			}
		}

		const glm::dmat4 bind = bindMatrix(body);
		const glm::dmat3 bindRotation =
			glm::dmat3(glm::mat4_cast(glm::normalize(body.bindRotation)));

		// Split into rigid islands and the skinned remainder. A mesh with no
		// keyword match has no islands and is skinned whole.
		const MeshSplit split =
			splitMesh(*entry.resource, body.rigidSubmeshKeywords, bind, bindRotation);
		if (split.splitDone) {
			entry.flexResource = split.flex;
			entry.rigidResource = split.rigid;
			entry.rigidParts = split.parts;
			entry.flexSourceSubmesh = split.flexSourceSubmesh;
		} else {
			entry.flexResource = entry.resource;
			entry.rigidResource.reset();
			entry.rigidParts.clear();
			entry.wheelAnchors.clear();
			entry.flexSourceSubmesh.resize(entry.resource->subMeshes.size());
			std::iota(entry.flexSourceSubmesh.begin(),
					  entry.flexSourceSubmesh.end(), 0u);
		}

		// Own GPU meshes. Never the ResourceManager instance: that one is shared
		// by every entity using the same handle, and the skinned vertices are
		// rewritten every frame.
		entry.gpuFlex = entry.flexResource
			? StaticMesh::create(entry.flexResource, BufferUsage::Dynamic)
			: nullptr;
		entry.gpuRigid = entry.rigidResource
			? StaticMesh::create(entry.rigidResource, BufferUsage::Static)
			: nullptr;
		if ((entry.flexResource && !entry.gpuFlex) ||
			(entry.rigidResource && !entry.gpuRigid)) {
			entry.retryFrame = frame + kLoadRetryFrames;
			return false;
		}

		entry.beamRestDirections.resize(body.beams.size());
		for (size_t i = 0; i < body.beams.size(); ++i) {
			const SoftBodyBeam& beam = body.beams[i];
			const glm::dvec3 delta = glm::dvec3(body.nodes[beam.b].restPosition) -
									 glm::dvec3(body.nodes[beam.a].restPosition);
			const double length = glm::length(delta);
			entry.beamRestDirections[i] =
				length > 1e-9 ? delta / length : glm::dvec3(0.0, 1.0, 0.0);
		}

		if (entry.flexResource) {
			entry.binding = bindingFor(path, body.builtTopologyKey,
									   entry.flexResource, body, bind);
			if (!entry.binding) {
				entry.retryFrame = frame + kLoadRetryFrames;
				return false;
			}
			buildSkinVertices(entry, body, bind);
		} else {
			entry.binding.reset();
			entry.skinVertices.clear();
			entry.skinned.clear();
		}
		bindRigidParts(entry, body, bind);

		entry.restScratch.resize(nodeCount);
		entry.currentScratch.resize(nodeCount);
		entry.nodeRotations.resize(nodeCount);
		entry.nodeRotationsF.resize(nodeCount);
		entry.nodeOffsetsF.resize(nodeCount);
		entry.lastSkinNodes.assign(nodeCount, glm::dvec3(0.0));
		entry.lastCentroid = glm::dvec3(0.0);
		entry.prepared = false;

		entry.meshHandle = meshComp.staticMeshHandle;
		entry.topologyKey = body.builtTopologyKey;
		entry.nodeCount = nodeCount;
		entry.keywords = body.rigidSubmeshKeywords;
		entry.bindPosition = body.bindPosition;
		entry.bindRotation = body.bindRotation;
		entry.bindScale = body.bindScale;
		entry.ready = true;

		VE_CORE_INFO_PRINT("SoftBodySkin: %zu rigid verts in %zu parts, %zu skinned verts | nodes=%zu topo=%llu bind=(%.2f,%.2f,%.2f) keywords='%s'",
						   entry.rigidResource ? entry.rigidResource->vertexBuffer.size() : 0,
						   entry.rigidParts.size(),
						   entry.flexResource ? entry.flexResource->vertexBuffer.size() : 0,
						   nodeCount,
						   static_cast<unsigned long long>(body.builtTopologyKey),
						   static_cast<double>(body.bindPosition.x),
						   static_cast<double>(body.bindPosition.y),
						   static_cast<double>(body.bindPosition.z),
						   body.rigidSubmeshKeywords.c_str());
		return true;
	}

	void SoftBodySkin::skinAndEmit(Body& entry, const SoftBodyComponent& body,
								   const StaticMeshComponent& meshComp, RenderContext& ctx) {
		const size_t nodeCount = body.nodes.size();
		if (nodeCount != entry.nodeCount || nodeCount == 0)
			return;

		glm::dvec3 centroid(0.0);
		for (size_t i = 0; i < nodeCount; ++i) {
			entry.currentScratch[i] = glm::dvec3(body.nodes[i].position);
			entry.restScratch[i] = glm::dvec3(body.nodes[i].restPosition);
			centroid += entry.currentScratch[i];
		}
		centroid /= static_cast<double>(nodeCount);

		// Rigid parts re-derive their transform from the nodes every frame; only
		// the skin and its upload are skipped while the lattice has not moved.
		double maxDelta = 0.0;
		if (entry.prepared) {
			for (size_t i = 0; i < nodeCount; ++i)
				maxDelta = (std::max)(maxDelta,
					glm::length(entry.currentScratch[i] - entry.lastSkinNodes[i]));
		}
		const bool moving = !entry.prepared || maxDelta > kRestEpsilon;

		if (moving) {
			// One rotation per node from the directions of its beams: the matrix
			// sum(current direction (x) rest direction) is the shape-matching
			// cross-covariance, and its polar rotation is the node's local frame.
			// Broken beams carry no reliable direction and are skipped.
			for (glm::dmat3& rotation : entry.nodeRotations)
				rotation = glm::dmat3(0.0);
			for (size_t i = 0; i < body.beams.size(); ++i) {
				const SoftBodyBeam& beam = body.beams[i];
				if (beam.broken || i >= entry.beamRestDirections.size())
					continue;
				const glm::dvec3 delta = entry.currentScratch[beam.b] -
										 entry.currentScratch[beam.a];
				const double length = glm::length(delta);
				if (length < 1e-9)
					continue;
				const glm::dmat3 covariance = glm::outerProduct(
					delta / length, entry.beamRestDirections[i]);
				entry.nodeRotations[beam.a] += covariance;
				entry.nodeRotations[beam.b] += covariance;
			}

			for (size_t i = 0; i < nodeCount; ++i) {
				entry.nodeRotations[i] = extractRotation(entry.nodeRotations[i]);
				entry.nodeRotationsF[i] = toMat3f(entry.nodeRotations[i]);
				entry.nodeOffsetsF[i] =
					glm::vec3(entry.currentScratch[i] - centroid);
			}

			if (entry.gpuFlex && !entry.skinVertices.empty()) {
				// Linear blend skinning on floats:
				//   v' = sum( w_i * ( x_i - centroid + R_i * (v0 - x_i0) ) )
				// with R_i blended for the normal and tangent so lighting follows
				// the deformation instead of staying at the rest orientation.
				const auto skinChunk = [&entry](int chunk) {
					const size_t begin = static_cast<size_t>(chunk) * kSkinChunk;
					const size_t end =
						(std::min)(begin + kSkinChunk, entry.skinVertices.size());
					for (size_t v = begin; v < end; ++v) {
						const SkinVertex& skin = entry.skinVertices[v];
						glm::vec3 position(0.0f);
						glm::mat3 blended(0.0f);
						for (int k = 0; k < kWeightsPerVertex; ++k) {
							const uint32_t node = skin.nodes[k];
							const glm::mat3& rotation = entry.nodeRotationsF[node];
							position += rotation * skin.offset[k] +
										skin.weights[k] * entry.nodeOffsetsF[node];
							blended += skin.weights[k] * rotation;
						}

						glm::vec3 normal = blended * skin.normal;
						const float normalLength = glm::length(normal);
						normal = normalLength > 1e-8f
							? normal / normalLength : glm::vec3(0.0f, 1.0f, 0.0f);

						// Keep the tangent orthogonal to the blended normal; the
						// mesh pass builds its TBN from these two.
						glm::vec3 tangent = blended * skin.tangent;
						tangent -= normal * glm::dot(normal, tangent);
						const float tangentLength = glm::length(tangent);
						tangent = tangentLength > 1e-8f
							? tangent / tangentLength
							: glm::normalize(glm::cross(normal,
								std::fabs(normal.x) < 0.9f
									? glm::vec3(1.0f, 0.0f, 0.0f)
									: glm::vec3(0.0f, 1.0f, 0.0f)));

						Vertex& out = entry.skinned[v];
						out.position = position;
						out.normal = normal;
						out.tangent = tangent;
					}
				};

				const int chunks = static_cast<int>(
					(entry.skinVertices.size() + kSkinChunk - 1) / kSkinChunk);
				if (chunks > 1 && JobSystem::get().threadCount() > 1)
					JobSystem::get().parallelFor(0, chunks, skinChunk).get();
				else
					for (int chunk = 0; chunk < chunks; ++chunk)
						skinChunk(chunk);

				entry.gpuFlex->updateVertices(entry.skinned.data(),
					static_cast<uint32_t>(entry.skinned.size() * sizeof(Vertex)));
			}

			entry.lastSkinNodes = entry.currentScratch;
			entry.lastCentroid = centroid;
			entry.prepared = true;
		}

		// Skinned remainder: centroid-local vertices translated by the centroid.
		if (entry.gpuFlex) {
			glm::dvec3 lower(std::numeric_limits<double>::max());
			glm::dvec3 upper(-std::numeric_limits<double>::max());
			for (const glm::dvec3& node : entry.currentScratch) {
				lower = glm::min(lower, node);
				upper = glm::max(upper, node);
			}

			DrawMeshCommand base;
			base.transform = glm::mat4(1.0f);
			base.worldPosition = ve::Vec3(entry.lastCentroid);
			base.transientMesh = entry.gpuFlex;
			base.renderLayer = static_cast<uint32_t>(meshComp.renderLayer);
			base.lod = 0;
			base.boundsCenter = toRenderSpaceChart(ve::Vec3(entry.lastCentroid), ctx);
			base.boundsExtent = glm::vec3((upper - lower) * 0.5) + glm::vec3(0.1f);
			base.boundsValid = true;

			const auto& submeshes = entry.gpuFlex->getSubmeshes();
			if (submeshes.empty()) {
				DrawMeshCommand cmd = base;
				cmd.materialHandle = meshComp.materialHandle;
				ctx.drawMeshCommands.push_back(cmd);
			} else {
				for (size_t i = 0; i < submeshes.size(); ++i) {
					DrawMeshCommand cmd = base;
					cmd.startIndex = submeshes[i].firstIndex;
					cmd.indexCount = submeshes[i].indexCount;
					cmd.materialHandle = submeshes[i].materialHandle;
					const size_t source = i < entry.flexSourceSubmesh.size()
						? entry.flexSourceSubmesh[i]
						: std::numeric_limits<size_t>::max();
					if (source < meshComp.submeshEntries.size() &&
						meshComp.submeshEntries[source].materialHandle.isValid())
						cmd.materialHandle =
							meshComp.submeshEntries[source].materialHandle;
					ctx.drawMeshCommands.push_back(cmd);
				}
			}
		}

		// Rigid islands: one rigid transform per part, blended from its nodes.
		if (entry.gpuRigid) {
			const auto& submeshes = entry.gpuRigid->getSubmeshes();
			for (const RigidPart& part : entry.rigidParts) {
				glm::dmat3 rotation(1.0);
				glm::dvec3 pivot(0.0);

				const SoftBodyWheel* wheel =
					part.wheel >= 0 && static_cast<size_t>(part.wheel) < body.wheels.size()
					? &body.wheels[part.wheel] : nullptr;
				if (wheel && wheel->bodyHandle != 0) {
					// Ride the rigid wheel: steer and rolling spin about the tyre's own
					// centre, so the mesh keeps its shape and hub. The mesh was baked
					// against the bind pose, so the live rotation is made relative to it.
					const glm::dquat bind = glm::normalize(glm::dquat(
						static_cast<double>(body.bindRotation.w),
						static_cast<double>(body.bindRotation.x),
						static_cast<double>(body.bindRotation.y),
						static_cast<double>(body.bindRotation.z)));
					const glm::dquat current = glm::normalize(glm::dquat(
						static_cast<double>(wheel->rotation.w),
						static_cast<double>(wheel->rotation.x),
						static_cast<double>(wheel->rotation.y),
						static_cast<double>(wheel->rotation.z)));
					rotation = glm::mat3_cast(current * glm::conjugate(bind));
					// The mesh turns about its measured axle, not about the authored
					// wheel centre, so a centred disc stays centred.
					glm::dvec3 anchor(wheel->bindCenter);
					const size_t wheelIndex = static_cast<size_t>(part.wheel);
					if (wheelIndex < entry.wheelAnchors.size() &&
						entry.wheelAnchors[wheelIndex].valid)
						anchor = entry.wheelAnchors[wheelIndex].center;
					pivot = glm::dvec3(wheel->center) + rotation * (part.pivot - anchor);
				}
				else {
					glm::dmat3 rotationSum(0.0);
					for (int k = 0; k < kWeightsPerVertex; ++k) {
						const uint32_t node = part.nodes[k];
						const double weight = static_cast<double>(part.weights[k]);
						if (weight == 0.0)
							continue;
						const glm::dmat3& nodeRotation = entry.nodeRotations[node];
						rotationSum += weight * nodeRotation;
						pivot += weight * (entry.currentScratch[node] +
										   nodeRotation * (part.pivot - entry.restScratch[node]));
					}
					rotation = extractRotation(rotationSum);
				}

				DrawMeshCommand base;
				base.transform = glm::mat4(toMat3f(rotation));
				base.worldPosition = ve::Vec3(pivot);
				base.transientMesh = entry.gpuRigid;
				base.renderLayer = static_cast<uint32_t>(meshComp.renderLayer);
				base.lod = 0;
				base.boundsCenter = toRenderSpaceChart(ve::Vec3(pivot), ctx);
				base.boundsExtent = glm::vec3(part.radius) + glm::vec3(0.1f);
				base.boundsValid = true;

				for (const std::pair<uint32_t, uint32_t>& slot : part.submeshes) {
					if (slot.first >= submeshes.size())
						continue;
					DrawMeshCommand cmd = base;
					cmd.startIndex = submeshes[slot.first].firstIndex;
					cmd.indexCount = submeshes[slot.first].indexCount;
					cmd.materialHandle = submeshes[slot.first].materialHandle;
					const uint32_t source = slot.second;
					if (source < meshComp.submeshEntries.size() &&
						meshComp.submeshEntries[source].materialHandle.isValid())
						cmd.materialHandle =
							meshComp.submeshEntries[source].materialHandle;
					ctx.drawMeshCommands.push_back(cmd);
				}
			}
		}
	}

}
