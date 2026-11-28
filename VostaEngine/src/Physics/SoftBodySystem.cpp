#include "vepch.h"
#include "SoftBodySystem.h"

#include "Scene/Components.h"
#include "Scene/EntityRegistry.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <vector>

namespace ve {

	namespace {

		// Small steps beat more iterations for XPBD's apparent stiffness: 8
		// substeps of 1/480 s with 4 sweeps each is the tuned baseline.
		constexpr int kSubSteps = 8;
		constexpr int kIterations = 4;
		// Plastic yield converges over a few frames instead of snapping the rest
		// length to the current one in a single step.
		constexpr float kYieldSpeed = 0.35f;
		// Positional friction: fraction of the substep's tangential displacement
		// cancelled while a node is touching something.
		constexpr float kFriction = 0.5f;
		// Contact corrections are applied to live positions, so a contact never
		// folds its own push into velocity unchecked. This ceiling catches the
		// rest: a deep correction that still lands in `previous` cannot launch a
		// node across the world on the following substep.
		constexpr float kMaxNodeSpeed = 80.0f;
		// Penetration below this reads as resting contact and gets no correction;
		// without it a body lying on another keeps trading millimetre pushes.
		constexpr float kContactSlop = 0.001f;
		// Sentinel for "this node touched nothing" in the per-node contact body.
		constexpr uint32_t kNoBody = UINT32_MAX;

		// xorshift32; the seed rides on the component so a PIE clone of the scene
		// starts from the same solve order.
		uint32_t nextRandom(uint32_t& state) {
			state ^= state << 13;
			state ^= state >> 17;
			state ^= state << 5;
			return state;
		}

		using Scalar = ve::Vec3::value_type;

		// The baked lattice this body resolves to, or null for the procedural box.
		// A handle whose slot is unloaded reads as null here, which matches what
		// initialize() falls back to, so both paths agree on the topology.
		Ref<SoftBodyCollisionAsset> collisionAssetOf(const SoftBodyComponent& body) {
			if (!body.collisionAsset.isValid())
				return nullptr;
			return ResourceManager::get<SoftBodyCollisionAsset>(body.collisionAsset);
		}

		// FNV-1a over the fields that decide the lattice's node/beam layout. The
		// solver excludes the pose (it writes the body's rotation back, so that
		// would rebuild every step); the editor preview includes it so dragging
		// the entity moves the wireframe.
		uint64_t hashTopology(const SoftBodyComponent& body,
							  const TransformComponent& transform, bool includePose) {
			uint64_t hash = 1469598103934665603ull;
			const auto mix = [&hash](const void* data, size_t size) {
				const auto* bytes = static_cast<const unsigned char*>(data);
				for (size_t i = 0; i < size; ++i) {
					hash ^= bytes[i];
					hash *= 1099511628211ull;
				}
			};
			// An assigned lattice owns the layout: its identity and revision stand
			// in for the generation parameters, which are then only inputs to the
			// editor's regeneration. A refresh (regenerate) bumps the revision and
			// rebuilds the nodes.
			const Ref<SoftBodyCollisionAsset> latticeAsset = collisionAssetOf(body);
			if (latticeAsset) {
				const uint32_t index = body.collisionAsset.index();
				const uint32_t generation = body.collisionAsset.generation();
				mix(&index, sizeof(index));
				mix(&generation, sizeof(generation));
				mix(&latticeAsset->revision, sizeof(latticeAsset->revision));
			}
			else {
				mix(&body.halfExtents, sizeof(body.halfExtents));
				const int divisions = std::min(body.divisions, kMaxSoftBodyDivisions);
				mix(&divisions, sizeof(divisions));
				mix(&body.wheelInset, sizeof(body.wheelInset));
			}
			const int flags = (body.enableWheels ? 1 : 0) | (body.driveLayout << 1);
			mix(&flags, sizeof(flags));
			mix(&transform.scale, sizeof(transform.scale));
			if (includePose) {
				mix(&transform.position, sizeof(transform.position));
				mix(&transform.rotation, sizeof(transform.rotation));
			}
			return hash;
		}

		// A node's contact sphere: the asset's per-node radius when it has one,
		// otherwise the component default.
		Scalar nodeRadiusOf(const SoftBodyComponent& body, const SoftBodyNode& node) {
			const float radius = node.radius > 0.0f ? node.radius : body.nodeRadius;
			return static_cast<Scalar>(std::max(radius, 0.001f));
		}

		bool sphereOverlapsBox(const ve::Vec3& c, Scalar radius,
							   const ve::Vec3& lo, const ve::Vec3& hi) {
			Scalar d2 = Scalar(0);
			for (int axis = 0; axis < 3; ++axis) {
				Scalar d = Scalar(0);
				if (c[axis] < lo[axis])
					d = lo[axis] - c[axis];
				else if (c[axis] > hi[axis])
					d = c[axis] - hi[axis];
				d2 += d * d;
			}
			return d2 <= radius * radius;
		}

		// Closest point on a triangle and its barycentric weights (Ericson,
		// Real-Time Collision Detection 5.1.5). Winding is irrelevant here: the
		// contact only needs the nearest surface point.
		ve::Vec3 closestPointOnTriangle(const ve::Vec3& p, const ve::Vec3& a,
										const ve::Vec3& b, const ve::Vec3& c,
										Scalar& wa, Scalar& wb, Scalar& wc) {
			const ve::Vec3 ab = b - a;
			const ve::Vec3 ac = c - a;
			const ve::Vec3 ap = p - a;
			const Scalar d1 = glm::dot(ab, ap);
			const Scalar d2 = glm::dot(ac, ap);
			if (d1 <= Scalar(0) && d2 <= Scalar(0)) {
				wa = Scalar(1);
				wb = Scalar(0);
				wc = Scalar(0);
				return a;
			}

			const ve::Vec3 bp = p - b;
			const Scalar d3 = glm::dot(ab, bp);
			const Scalar d4 = glm::dot(ac, bp);
			if (d3 >= Scalar(0) && d4 <= d3) {
				wa = Scalar(0);
				wb = Scalar(1);
				wc = Scalar(0);
				return b;
			}

			const Scalar vc = d1 * d4 - d3 * d2;
			if (vc <= Scalar(0) && d1 >= Scalar(0) && d3 <= Scalar(0)) {
				const Scalar v = d1 / (d1 - d3);
				wa = Scalar(1) - v;
				wb = v;
				wc = Scalar(0);
				return a + ab * v;
			}

			const ve::Vec3 cp = p - c;
			const Scalar d5 = glm::dot(ab, cp);
			const Scalar d6 = glm::dot(ac, cp);
			if (d6 >= Scalar(0) && d5 <= d6) {
				wa = Scalar(0);
				wb = Scalar(0);
				wc = Scalar(1);
				return c;
			}

			const Scalar vb = d5 * d2 - d1 * d6;
			if (vb <= Scalar(0) && d2 >= Scalar(0) && d6 <= Scalar(0)) {
				const Scalar w = d2 / (d2 - d6);
				wa = Scalar(1) - w;
				wb = Scalar(0);
				wc = w;
				return a + ac * w;
			}

			const Scalar va = d3 * d6 - d5 * d4;
			if (va <= Scalar(0) && (d4 - d3) >= Scalar(0) && (d5 - d6) >= Scalar(0)) {
				const Scalar w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
				wa = Scalar(0);
				wb = Scalar(1) - w;
				wc = w;
				return b + (c - b) * w;
			}

			const Scalar sum = va + vb + vc;
			if (!(std::fabs(sum) > Scalar(1e-18))) {
				// Degenerate (collapsed) triangle: any corner is as close as any
				// other, so fall back to one and let the caller drop the pair.
				wa = Scalar(1);
				wb = Scalar(0);
				wc = Scalar(0);
				return a;
			}
			const Scalar invSum = Scalar(1) / sum;
			const Scalar v = vb * invSum;
			const Scalar w = vc * invSum;
			wa = Scalar(1) - v - w;
			wb = v;
			wc = w;
			return a + ab * v + ac * w;
		}

		// Static AABB tree over one body's collision triangles. The surface
		// deforms with the nodes, so it is rebuilt once per substep; queries then
		// run against the same tree for every iteration of that substep.
		struct ContactBvh {
			struct Node {
				ve::Vec3 lo;
				ve::Vec3 hi;
				int32_t left = -1;
				int32_t right = -1;
				int32_t first = 0;
				int32_t count = 0;
			};

			struct Box {
				ve::Vec3 lo;
				ve::Vec3 hi;
				ve::Vec3 centroid;
			};

			std::vector<Node> nodes;
			std::vector<uint32_t> order;
			std::vector<Box> boxes;

			void clear() {
				nodes.clear();
				order.clear();
				boxes.clear();
			}

			bool rebuild(const SoftBodyComponent& body) {
				clear();
				const size_t count = body.triangles.size();
				if (count == 0)
					return false;

				boxes.resize(count);
				for (size_t i = 0; i < count; ++i) {
					const SoftBodyTriangle& triangle = body.triangles[i];
					const ve::Vec3& a = body.nodes[triangle.a].position;
					const ve::Vec3& b = body.nodes[triangle.b].position;
					const ve::Vec3& c = body.nodes[triangle.c].position;
					Box& box = boxes[i];
					box.lo = glm::min(a, glm::min(b, c));
					box.hi = glm::max(a, glm::max(b, c));
					box.centroid = (a + b + c) * Scalar(1.0 / 3.0);
				}

				order.resize(count);
				std::iota(order.begin(), order.end(), 0u);
				nodes.reserve(count / 2 + 1);
				build(0, static_cast<int32_t>(count));
				return true;
			}

			template <typename Fn>
			void querySphere(const ve::Vec3& center, Scalar radius, Fn&& fn) const {
				if (nodes.empty())
					return;
				int32_t stack[64];
				int32_t top = 0;
				stack[top++] = 0;
				while (top > 0) {
					const Node& node = nodes[stack[--top]];
					if (!sphereOverlapsBox(center, radius, node.lo, node.hi))
						continue;
					if (node.count > 0) {
						for (int32_t i = 0; i < node.count; ++i)
							fn(order[static_cast<size_t>(node.first + i)]);
					}
					else if (top + 2 <= 64) {
						stack[top++] = node.left;
						stack[top++] = node.right;
					}
				}
			}

		private:
			int32_t build(int32_t first, int32_t count) {
				const int32_t index = static_cast<int32_t>(nodes.size());
				nodes.push_back(Node{});

				ve::Vec3 lo = boxes[order[first]].lo;
				ve::Vec3 hi = boxes[order[first]].hi;
				ve::Vec3 centroidLo = boxes[order[first]].centroid;
				ve::Vec3 centroidHi = centroidLo;
				for (int32_t i = 1; i < count; ++i) {
					const Box& box = boxes[order[first + i]];
					lo = glm::min(lo, box.lo);
					hi = glm::max(hi, box.hi);
					centroidLo = glm::min(centroidLo, box.centroid);
					centroidHi = glm::max(centroidHi, box.centroid);
				}
				nodes[index].lo = lo;
				nodes[index].hi = hi;

				if (count <= 4) {
					nodes[index].first = first;
					nodes[index].count = count;
					return index;
				}

				const ve::Vec3 extent = centroidHi - centroidLo;
				int axis = 0;
				if (extent.y > extent[axis])
					axis = 1;
				if (extent.z > extent[axis])
					axis = 2;

				const int32_t mid = count / 2;
				std::nth_element(order.begin() + first, order.begin() + first + mid,
								 order.begin() + first + count,
								 [this, axis](uint32_t x, uint32_t y) {
									 return boxes[x].centroid[axis] < boxes[y].centroid[axis];
								 });

				const int32_t left = build(first, mid);
				const int32_t right = build(first + mid, count - mid);
				nodes[index].left = left;
				nodes[index].right = right;
				return index;
			}
		};

		struct BodySpan {
			ve::Vec3 lo;
			ve::Vec3 hi;
			Scalar radius;
		};

		BodySpan bodySpan(const SoftBodyComponent& body) {
			const Scalar big = std::numeric_limits<Scalar>::max();
			BodySpan span;
			span.lo = ve::Vec3(big);
			span.hi = ve::Vec3(-big);
			span.radius = Scalar(0);
			for (const SoftBodyNode& node : body.nodes) {
				span.lo = glm::min(span.lo, node.position);
				span.hi = glm::max(span.hi, node.position);
				span.radius = (std::max)(span.radius, nodeRadiusOf(body, node));
			}
			return span;
		}

		// True when the two node sets' spheres can touch at all. Both directions
		// matter: either body can be the one whose nodes are the probes.
		bool spansOverlap(const BodySpan& a, const BodySpan& b) {
			for (int axis = 0; axis < 3; ++axis) {
				if (a.hi[axis] + a.radius < b.lo[axis] - b.radius)
					return false;
				if (b.hi[axis] + b.radius < a.lo[axis] - a.radius)
					return false;
			}
			return true;
		}

		// The one contact a node is allowed to remember per substep, used after
		// the solve to remove the approaching normal velocity at that surface.
		// `surface` is null for the world (ground, terrain, rigid bodies), whose
		// velocity is treated as zero.
		struct SubstepContact {
			ve::Vec3 normal{ 0.0 };
			SoftBodyComponent* surface = nullptr;
			uint32_t a = 0;
			uint32_t b = 0;
			uint32_t c = 0;
			Scalar wa = Scalar(0);
			Scalar wb = Scalar(0);
			Scalar wc = Scalar(0);
			bool valid = false;
		};

		// Resolve one body's node spheres against the other body's collision
		// triangles. Positions are read live and corrections are applied
		// immediately, so several triangles touching the same node each see the
		// node where their predecessor left it -- the over-push a snapshot would
		// produce is what used to fling nodes out of the car.
		//
		// Every push also lands in `previous`, so the separation does not turn
		// into outward velocity at the end of the substep; the normal velocity is
		// dealt with once, after the solve, from the recorded contact.
		void resolveNodeTriangleContacts(SoftBodyComponent& probe, SoftBodyComponent& surface,
										 const ContactBvh& surfaceBvh,
										 std::vector<SubstepContact>& records) {
			const size_t nodeCount = probe.nodes.size();
			for (size_t index = 0; index < nodeCount; ++index) {
				SoftBodyNode& node = probe.nodes[index];
				if (node.invMass <= 0.0f)
					continue;
				const Scalar radius = nodeRadiusOf(probe, node);
				surfaceBvh.querySphere(node.position, radius, [&](uint32_t triangleIndex) {
					const SoftBodyTriangle& triangle = surface.triangles[triangleIndex];
					SoftBodyNode& n0 = surface.nodes[triangle.a];
					SoftBodyNode& n1 = surface.nodes[triangle.b];
					SoftBodyNode& n2 = surface.nodes[triangle.c];

					Scalar wa, wb, wc;
					const ve::Vec3 closest = closestPointOnTriangle(
						node.position, n0.position, n1.position, n2.position, wa, wb, wc);

					ve::Vec3 delta = node.position - closest;
					const Scalar distance = glm::length(delta);
					ve::Vec3 normal;
					if (distance > Scalar(1e-6)) {
						normal = delta / distance;
					}
					else {
						// Centre exactly on the surface: use the face normal. A
						// collapsed triangle has none, so the pair is skipped.
						const ve::Vec3 face = glm::cross(n1.position - n0.position,
														 n2.position - n0.position);
						const Scalar faceLength = glm::length(face);
						if (faceLength <= Scalar(1e-9))
							return;
						normal = face / faceLength;
					}

					const Scalar depth = radius - distance;
					if (depth <= Scalar(kContactSlop))
						return;

					const Scalar invProbe = node.invMass;
					const Scalar wSum = invProbe +
						wa * wa * n0.invMass + wb * wb * n1.invMass + wc * wc * n2.invMass;
					if (!(wSum > Scalar(1e-12)))
						return;

					const Scalar correction = depth / wSum;
					const ve::Vec3 pushProbe = normal * (correction * invProbe);
					const ve::Vec3 push0 = normal * (correction * (wa * n0.invMass));
					const ve::Vec3 push1 = normal * (correction * (wb * n1.invMass));
					const ve::Vec3 push2 = normal * (correction * (wc * n2.invMass));
					node.position += pushProbe;
					node.previous += pushProbe;
					n0.position -= push0;
					n0.previous -= push0;
					n1.position -= push1;
					n1.previous -= push1;
					n2.position -= push2;
					n2.previous -= push2;

					// Tangential slip is cancelled as a positional drag, the same
					// way a ground contact is handled. The correction's normal
					// component is projected out, so friction does not undo it.
					const ve::Vec3 probeMove = node.position - node.previous;
					const ve::Vec3 surfaceMove =
						(n0.position - n0.previous) * wa +
						(n1.position - n1.previous) * wb +
						(n2.position - n2.previous) * wc;
					const ve::Vec3 slip = probeMove - surfaceMove;
					const ve::Vec3 tangential = slip - normal * glm::dot(slip, normal);

					SubstepContact& record = records[index];
					record.normal = normal;
					record.surface = &surface;
					record.a = triangle.a;
					record.b = triangle.b;
					record.c = triangle.c;
					record.wa = wa;
					record.wb = wb;
					record.wc = wc;
					record.valid = true;

					if (glm::dot(tangential, tangential) <= Scalar(0))
						return;

					// Friction is the one contact correction that may change
					// velocity: it is what turns slide into heat, so only the
					// normal separation above is kept out of `previous`.
					const Scalar drag = Scalar(kFriction) / wSum;
					node.position -= tangential * (drag * invProbe);
					n0.position += tangential * (drag * (wa * n0.invMass));
					n1.position += tangential * (drag * (wb * n1.invMass));
					n2.position += tangential * (drag * (wc * n2.invMass));
				});
			}
		}

		void initialize(SoftBodyComponent& body, const TransformComponent& transform) {
			// A baked lattice wins when it resolves; otherwise the procedural box is
			// rebuilt from the authored parameters. Both produce the same local
			// spec, so the world-space mapping below is the only shared step.
			const Ref<SoftBodyCollisionAsset> latticeAsset = collisionAssetOf(body);
			if (body.collisionAsset.isValid() && !latticeAsset)
				VE_CORE_WARN_PRINT("SoftBodySystem: collision lattice does not resolve; "
								   "using the procedural box.");
			if (!latticeAsset && body.divisions > kMaxSoftBodyDivisions)
				VE_CORE_WARN_PRINT("SoftBodySystem: divisions %d exceeds %d; clamped.",
								   body.divisions, kMaxSoftBodyDivisions);

			const SoftBodyLatticeSpec spec = latticeAsset
				? latticeAsset->lattice
				: buildBoxLattice(body.halfExtents, body.divisions, body.wheelInset);
			if (spec.nodes.empty() || spec.beams.empty())
				return;

			const float nodeCount = static_cast<float>(spec.nodes.size());
			const float invMass = nodeCount / std::max(body.totalMass, 0.001f);

			body.nodes.clear();
			body.nodes.reserve(spec.nodes.size());
			for (size_t i = 0; i < spec.nodes.size(); ++i) {
				const glm::vec3& local = spec.nodes[i];
				const glm::vec3 world = transform.rotation * (transform.scale * local);

				SoftBodyNode node;
				node.position = transform.position + ve::Vec3(world);
				node.previous = node.position;
				node.restPosition = node.position;
				node.invMass = invMass;
				node.radius = i < spec.nodeRadius.size()
					? (std::max)(spec.nodeRadius[i], 0.0f)
					: 0.0f;
				body.nodes.push_back(node);
			}

			body.beams.clear();
			body.beams.reserve(spec.beams.size());
			for (const SoftBodyLatticeSpec::Beam& source : spec.beams) {
				SoftBodyBeam beam;
				beam.a = source.a;
				beam.b = source.b;
				beam.restLength = static_cast<float>(
					glm::length(body.nodes[beam.b].position - body.nodes[beam.a].position));
				beam.strengthScale = (std::max)(source.strengthScale, 0.01f);
				beam.group = source.group;
				body.beams.push_back(beam);
			}

			// Part break thresholds. Groups the asset does not list break only by
			// their per-beam force.
			body.groupStrength.clear();
			body.groupStrength.reserve(spec.groupStrength.size());
			for (float strength : spec.groupStrength)
				body.groupStrength.push_back((std::max)(strength, 0.0f));

			body.triangles.clear();
			body.triangles.reserve(spec.triangles.size());
			for (const SoftBodyLatticeSpec::Triangle& source : spec.triangles) {
				if (source.a >= spec.nodes.size() || source.b >= spec.nodes.size() ||
					source.c >= spec.nodes.size())
					continue;
				if (source.a == source.b || source.b == source.c || source.a == source.c)
					continue;
				body.triangles.push_back({ source.a, source.b, source.c, source.group });
			}
			if (body.triangles.empty())
				VE_CORE_WARN_PRINT("SoftBodySystem: lattice has no collision triangles; "
								   "car-car contact is disabled until it is regenerated.");

			body.solveOrder.resize(body.beams.size());
			for (size_t i = 0; i < body.solveOrder.size(); ++i)
				body.solveOrder[i] = static_cast<uint32_t>(i);

			// Support count per node, so snapping a beam can tell when a node has
			// lost its last connection.
			for (const SoftBodyBeam& beam : body.beams) {
				body.nodes[beam.a].intactBeams++;
				body.nodes[beam.b].intactBeams++;
			}

			body.anchor = transform.position;
			body.renderedCenter = transform.position;
			// A fresh lattice is one component: the fracture pass recomputes the
			// labels only when the broken-beam count moves past this.
			body.componentLabel.clear();
			body.mainComponent = 0xFFFFFFFFu;
			body.brokenBeams = 0;
			// Bind pose for skinning: the transform the lattice (and the visual
			// mesh it drives) was generated at. The solver overwrites the
			// transform's pose every step, so this has to be captured here.
			body.bindPosition = transform.position;
			body.bindRotation = transform.rotation;
			body.bindScale = transform.scale;
			body.initialized = true;
			body.builtTopologyKey = hashTopology(body, transform, false);
			body.appliedMass = body.totalMass;

			// Wheels are opt-in: a wheel-less body keeps its P1 behaviour. Clear the
			// frame nodes too, so computeSoftBodyChassisFrame cannot read stale
			// indices and write an orientation for a body that has no chassis.
			body.wheels.clear();
			if (!body.enableWheels || spec.wheels.size() != 4) {
				body.frameNodes[0] = body.frameNodes[1] = body.frameNodes[2] =
					body.frameNodes[3] = 0;
				return;
			}

			// Chassis frame from the outermost face-centre nodes: the full
			// half-extent on each axis gives long lever arms, so node jitter does
			// not tilt the frame. Local -Z is forward (engine camera convention).
			// computeSoftBodyChassisFrame re-derives the basis from live positions.
			for (int i = 0; i < 4; ++i)
				body.frameNodes[i] = spec.frameNodes[i];
			body.frameUp = transform.rotation * glm::vec3(0.0f, 1.0f, 0.0f);
			body.frameForward = transform.rotation * glm::vec3(0.0f, 0.0f, -1.0f);

			// Four wheel hubs at the bottom corners, each bound to a 2x2 bottom
			// patch. Wheels follow the deformable frame without joining the
			// lattice, which is what makes a raycast suspension enough. The blend
			// weights are measured here against the world-space hub, so scale and
			// rotation of the bind transform are accounted for.
			const int layout = std::clamp(body.driveLayout, 0, 2);
			body.wheels.reserve(4);
			for (const SoftBodyLatticeSpec::WheelAnchor& anchor : spec.wheels) {
				const ve::Vec3 hub = transform.position +
					ve::Vec3(transform.rotation * (transform.scale * anchor.hub));

				SoftBodyWheel wheel;
				wheel.front = anchor.hub.z < 0.0f;
				wheel.driven = layout == 2 || (layout == 0 && !wheel.front) ||
							   (layout == 1 && wheel.front);

				float totalWeight = 0.0f;
				for (int i = 0; i < 4; ++i) {
					const uint32_t nodeIndex = anchor.nodes[i];
					wheel.nodes[i] = nodeIndex;
					const float distance = static_cast<float>(
						glm::length(body.nodes[nodeIndex].position - hub));
					wheel.weights[i] = 1.0f / (distance + 1e-3f);
					totalWeight += wheel.weights[i];
				}
				for (int i = 0; i < 4; ++i)
					wheel.weights[i] /= totalWeight;

				// Editor preview: only VehicleSystem recomputes the mount, and it does
				// not run while editing, so seed it the way the runtime would. Only
				// the node centroid's horizontal offset is slid onto the authored
				// hub; its height is left alone so the body's clearance does not
				// move.
				ve::Vec3 nodeHub(0.0);
				for (int i = 0; i < 4; ++i)
					nodeHub += body.nodes[wheel.nodes[i]].position *
							   static_cast<Scalar>(wheel.weights[i]);
				const glm::vec3 delta = glm::vec3(hub - nodeHub);
				const glm::vec3 lateral =
					delta - body.frameUp * glm::dot(delta, body.frameUp);
				wheel.hub = nodeHub + ve::Vec3(lateral);
				wheel.contact = hub;

				// The authored wheel centre: the point the renderer matches wheel
				// islands against, and the point VehicleSystem realigns the strut to.
				wheel.bindCenter = hub;
				wheel.center = wheel.hub - ve::Vec3(body.frameUp) *
					static_cast<Scalar>(std::max(body.suspensionRest, 0.02f));
				wheel.rotation = transform.rotation;

				body.wheels.push_back(wheel);
			}
		}

		// Connected components over the unbroken beams. Rebuilt only when the
		// broken-beam count moves, so a steady frame costs one integer compare.
		// The largest component of live nodes is the main body: the transform and
		// the wheels follow it, while detached parts keep simulating on their own.
		void updateComponents(SoftBodyComponent& body) {
			const size_t count = body.nodes.size();
			if (count == 0)
				return;

			uint32_t broken = 0;
			for (const SoftBodyBeam& beam : body.beams)
				broken += beam.broken ? 1u : 0u;
			if (broken == body.brokenBeams && body.componentLabel.size() == count)
				return;
			body.brokenBeams = broken;

			std::vector<uint32_t> parent(count);
			for (size_t i = 0; i < count; ++i)
				parent[i] = static_cast<uint32_t>(i);
			const auto findRoot = [&parent](uint32_t x) {
				while (parent[x] != x) {
					parent[x] = parent[parent[x]];
					x = parent[x];
				}
				return x;
			};
			for (const SoftBodyBeam& beam : body.beams) {
				if (beam.broken || beam.a >= count || beam.b >= count)
					continue;
				const uint32_t a = findRoot(beam.a);
				const uint32_t b = findRoot(beam.b);
				if (a != b)
					parent[b] = a;
			}

			std::vector<uint32_t> liveCount(count, 0);
			body.componentLabel.resize(count);
			for (size_t i = 0; i < count; ++i) {
				const uint32_t root = findRoot(static_cast<uint32_t>(i));
				body.componentLabel[i] = root;
				if (body.nodes[i].invMass > 0.0f)
					liveCount[root]++;
			}

			uint32_t mainComponent = 0;
			uint32_t best = 0;
			for (size_t i = 0; i < count; ++i) {
				const uint32_t root = body.componentLabel[i];
				if (liveCount[root] > best) {
					best = liveCount[root];
					mainComponent = root;
				}
			}
			body.mainComponent = mainComponent;

			for (SoftBodyWheel& wheel : body.wheels) {
				bool attached = true;
				for (int i = 0; i < 4; ++i) {
					const uint32_t node = wheel.nodes[i];
					if (node >= count || body.nodes[node].invMass <= 0.0f ||
						body.componentLabel[node] != mainComponent) {
						attached = false;
						break;
					}
				}
				wheel.attached = attached;
			}
		}

	}

	VE_API bool computeSoftBodyChassisFrame(const SoftBodyComponent& body,
											glm::vec3& outForward, glm::vec3& outUp) {
		const size_t count = body.nodes.size();
		for (int i = 0; i < 4; ++i)
			if (body.frameNodes[i] >= count)
				return false;

		// A fracture can leave the reference nodes on a detached part; then the
		// frame no longer describes the car and the caller keeps its last axes.
		if (body.componentLabel.size() == count) {
			for (int i = 0; i < 4; ++i)
				if (body.componentLabel[body.frameNodes[i]] != body.mainComponent)
					return false;
		}

		const glm::vec3 center = glm::vec3(body.nodes[body.frameNodes[0]].position);
		glm::vec3 forward = glm::vec3(body.nodes[body.frameNodes[3]].position) - center;
		glm::vec3 right = glm::vec3(body.nodes[body.frameNodes[1]].position) - center;

		const float forwardLength = glm::length(forward);
		if (forwardLength <= 1e-4f)
			return false;
		forward /= forwardLength;

		// Gram-Schmidt the right axis against forward; a folding frame can pull it
		// nearly parallel, which leaves no usable up direction.
		right -= forward * glm::dot(right, forward);
		const float rightLength = glm::length(right);
		if (rightLength <= 1e-4f)
			return false;
		right /= rightLength;

		const glm::vec3 up = glm::cross(right, forward);
		const float upLength = glm::length(up);
		if (upLength <= 1e-4f)
			return false;

		outForward = forward;
		outUp = up / upLength;
		return true;
	}

	void SoftBodySystem::buildRestPose(EntityRegistry& registry) {
		for (uint32_t entityId : registry.group<SoftBodyComponent, TransformComponent>()) {
			SoftBodyComponent& body = registry.get<SoftBodyComponent>(entityId);
			// Only a wireframe or a chase-cam target has an editor-side consumer;
			// leave a body with neither untouched.
			if (!body.debugDraw && !body.enableWheels)
				continue;

			const TransformComponent& transform = registry.get<TransformComponent>(entityId);
			// The editor calls this every frame; only a real change (an edited
			// field or a dragged/rotated entity) should rebuild the lattice.
			const uint64_t stamp = hashTopology(body, transform, true);
			if (body.initialized && body.previewStamp == stamp)
				continue;

			initialize(body, transform);
			body.previewStamp = stamp;
		}
	}

	void SoftBodySystem::step(EntityRegistry& registry, float fixedDelta,
							  const glm::vec3& gravity, const SoftBodyContactQuery& contacts) {
		if (fixedDelta <= 0.0f)
			return;

		// Per-body settings resolved once; the substep loop below is global so two
		// bodies meet at the same point in time when their surfaces are tested.
		struct Active {
			SoftBodyComponent* body;
			TransformComponent* transform;
			float alphaTilde;
			Scalar retention;
			// Entity id of the collider each node's cached contact plane came
			// from (kNoBody when the node touches nothing); parallel to nodes.
			std::vector<uint32_t> contactBodies;
			// Deepest contact each node made during the current substep, consumed
			// by the velocity pass; parallel to nodes.
			std::vector<SubstepContact> contactRecord;
		};
		std::vector<Active> active;

		const Scalar h = static_cast<Scalar>(fixedDelta) / static_cast<Scalar>(kSubSteps);
		const Scalar invH = Scalar(1) / h;

		for (uint32_t entityId : registry.group<SoftBodyComponent, TransformComponent>()) {
			SoftBodyComponent& body = registry.get<SoftBodyComponent>(entityId);
			TransformComponent& transform = registry.get<TransformComponent>(entityId);

			const bool wasInitialized = body.initialized;
			if (!wasInitialized || hashTopology(body, transform, false) != body.builtTopologyKey) {
				initialize(body, transform);
				if (!wasInitialized) {
					VE_CORE_INFO_PRINT(
						"SoftBody: entity %u %s lattice, nodes=%zu beams=%zu tri=%zu at (%.2f,%.2f,%.2f) scale=(%.3f,%.3f,%.3f)",
						entityId, collisionAssetOf(body) ? "asset" : "proc", body.nodes.size(),
						body.beams.size(), body.triangles.size(),
						static_cast<double>(transform.position.x),
						static_cast<double>(transform.position.y),
						static_cast<double>(transform.position.z),
						static_cast<double>(transform.scale.x),
						static_cast<double>(transform.scale.y),
						static_cast<double>(transform.scale.z));
				}
			}
			if (body.nodes.empty() || body.beams.empty()) {
				for (SoftBodyNode& node : body.nodes)
					node.externalForce = ve::Vec3(0.0);
				continue;
			}

			// The renderer takes the visual mesh over as soon as the body is
			// actually simulated; the editor's rest-pose preview never gets here.
			body.simulated = true;

			// Mass is not topology: rescale inverse masses in place so editing it
			// mid-play keeps the deformed frame. A frozen (orphaned) node stays so.
			if (body.appliedMass != body.totalMass) {
				const float invMass = static_cast<float>(body.nodes.size()) /
									  std::max(body.totalMass, 0.001f);
				for (SoftBodyNode& node : body.nodes) {
					if (node.intactBeams > 0)
						node.invMass = invMass;
				}
				body.appliedMass = body.totalMass;
			}

			// The author dragged the entity since the last step: move the lattice
			// with it instead of letting the solver pull it back.
			const ve::Vec3 moved = transform.position - body.renderedCenter;
			if (glm::dot(moved, moved) > 1e-12) {
				for (SoftBodyNode& node : body.nodes) {
					node.position += moved;
					node.previous += moved;
				}
				body.anchor += moved;
				body.renderedCenter = transform.position;
			}

			// Beam forces accumulate as a per-frame peak, so the fracture pass sees
			// the force of the substep that peaked, not just the last one.
			for (SoftBodyBeam& beam : body.beams)
				beam.peakForce = 0.0f;

			Active entry;
			entry.body = &body;
			entry.transform = &transform;
			entry.alphaTilde = std::max(body.compliance, 0.0f) / static_cast<float>(h * h);
			// Damping is per second, like Jolt's linear damping: the node loses
			// `damping` of its velocity over a second, so a free-falling body
			// accelerates normally instead of settling at a terminal speed.
			entry.retention = static_cast<Scalar>(
				std::max(0.0f, 1.0f - std::max(body.damping, 0.0f) * static_cast<float>(h)));
			entry.contactBodies.assign(body.nodes.size(), kNoBody);
			entry.contactRecord.assign(body.nodes.size(), SubstepContact{});
			active.push_back(entry);
		}

		if (active.empty())
			return;

		const ve::Vec3 gravityStep = ve::Vec3(gravity) * h;
		const Scalar maxSpeed = Scalar(kMaxNodeSpeed);

		// Contact trees outlive one substep but not one step: thread_local so two
		// worlds stepping on different threads never share them.
		static thread_local std::vector<ContactBvh> contactTrees;
		contactTrees.resize(active.size());

		for (int substep = 0; substep < kSubSteps; ++substep) {
			// Velocity prediction. External forces (wheels) are integrated here
			// rather than as one impulse, so the result does not change with the
			// substep count. A frozen node (invMass 0) has no support left; leave
			// it where it stopped instead of letting it fall.
			for (Active& e : active) {
				for (SubstepContact& record : e.contactRecord)
					record.valid = false;
				for (SoftBodyNode& node : e.body->nodes) {
					if (node.invMass <= 0.0f)
						continue;
					ve::Vec3 velocity = (node.position - node.previous) * invH;
					velocity += gravityStep;
					velocity += node.externalForce *
								(static_cast<Scalar>(node.invMass) * h);
					const Scalar speedSq = glm::dot(velocity, velocity);
					if (speedSq > maxSpeed * maxSpeed)
						velocity *= maxSpeed / std::sqrt(speedSq);
					node.previous = node.position;
					node.position += velocity * h;
				}
			}

			// Contact planes come from one Jolt query per node per fixed step,
			// taken right after the first prediction. The world does not move
			// between substeps, so the planes are projected every substep without
			// re-querying -- eight times fewer narrow-phase calls.
			if (substep == 0) {
				for (Active& e : active) {
					const size_t nodeCount = e.body->nodes.size();
					for (size_t nodeIndex = 0; nodeIndex < nodeCount; ++nodeIndex) {
						SoftBodyNode& node = e.body->nodes[nodeIndex];
						e.contactBodies[nodeIndex] = kNoBody;
						if (node.invMass <= 0.0f) {
							node.contactLimit = ve::Vec3::value_type(-1e30);
							continue;
						}
						ve::Vec3 normal(0.0);
						float depth = 0.0f;
						uint32_t hitBody = kNoBody;
						if (!contacts.deepestContact(node.position, static_cast<float>(nodeRadiusOf(*e.body, node)),
													 normal, depth, hitBody) ||
							depth <= 0.0f) {
							node.contactLimit = ve::Vec3::value_type(-1e30);
							continue;
						}
						e.contactBodies[nodeIndex] = hitBody;
						node.contactNormal = normal;
						node.contactLimit = glm::dot(normal, node.position) +
											static_cast<Scalar>(depth);
					}
				}
			}

			// Car-car surface tests. Trees are rebuilt once per substep; the
			// iterations below re-query them while the nodes they are built from
			// only move by contact and constraint corrections.
			std::vector<BodySpan> spans(active.size());
			std::vector<uint8_t> needsTree(active.size(), 0);
			bool anyPair = false;
			for (size_t i = 0; i < active.size(); ++i)
				spans[i] = bodySpan(*active[i].body);
			for (size_t i = 0; i < active.size(); ++i) {
				if (active[i].body->triangles.empty())
					continue;
				for (size_t j = i + 1; j < active.size(); ++j) {
					if (active[j].body->triangles.empty())
						continue;
					if (!spansOverlap(spans[i], spans[j]))
						continue;
					needsTree[i] = 1;
					needsTree[j] = 1;
					anyPair = true;
				}
			}
			if (anyPair) {
				for (size_t i = 0; i < active.size(); ++i) {
					if (needsTree[i])
						contactTrees[i].rebuild(*active[i].body);
					else
						contactTrees[i].clear();
				}
			}

			// Beam lambdas and solve orders are per-substep state, shared by every
			// iteration below.
			for (Active& e : active) {
				SoftBodyComponent& body = *e.body;
				for (SoftBodyBeam& beam : body.beams)
					beam.lambda = 0.0f;

				// Gauss-Seidel is order dependent; a fresh shuffle every substep
				// keeps the body from drifting in a fixed direction.
				for (size_t i = body.solveOrder.size(); i > 1; --i)
					std::swap(body.solveOrder[i - 1], body.solveOrder[nextRandom(body.rngState) % i]);
			}

			for (int iteration = 0; iteration < kIterations; ++iteration) {
				for (Active& e : active) {
					SoftBodyComponent& body = *e.body;
					const float alphaTilde = e.alphaTilde;

					for (uint32_t beamIndex : body.solveOrder) {
						SoftBodyBeam& beam = body.beams[beamIndex];
						if (beam.broken)
							continue;

						SoftBodyNode& a = body.nodes[beam.a];
						SoftBodyNode& b = body.nodes[beam.b];
						const ve::Vec3 delta = b.position - a.position;
						const float length = static_cast<float>(glm::length(delta));
						if (length < 1e-6f)
							continue;

						const float w = a.invMass + b.invMass;
						const float denominator = w + alphaTilde;
						if (denominator <= 0.0f)
							continue;

						const float C = length - beam.restLength;
						const float dLambda = (-C - alphaTilde * beam.lambda) / denominator;
						beam.lambda += dLambda;

						const ve::Vec3 gradient = delta / static_cast<Scalar>(length);
						a.position -= gradient * static_cast<Scalar>(a.invMass * dLambda);
						b.position += gradient * static_cast<Scalar>(b.invMass * dLambda);
					}
				}

				// Surface contacts alternate with the beam sweeps, not after them:
				// a triangle that pushes a node has the beam lengths restored
				// before the substep ends. Each ordered pair runs once per
				// iteration, both directions.
				if (anyPair) {
					for (size_t i = 0; i < active.size(); ++i) {
						if (!needsTree[i])
							continue;
						for (size_t j = i + 1; j < active.size(); ++j) {
							if (!needsTree[j] || !spansOverlap(spans[i], spans[j]))
								continue;
							resolveNodeTriangleContacts(*active[i].body, *active[j].body,
														contactTrees[j], active[i].contactRecord);
							resolveNodeTriangleContacts(*active[j].body, *active[i].body,
														contactTrees[i], active[j].contactRecord);
						}
					}
				}
			}

			// XPBD multiplier -> newtons (lambda carries N.s^2). Sampling every
			// substep keeps the frame's peak, not just whatever the last substep
			// settled at; the fracture pass below reads it.
			const Scalar hh = h * h;
			for (Active& e : active) {
				for (SoftBodyBeam& beam : e.body->beams) {
					if (beam.broken)
						continue;
					const Scalar force = std::fabs(static_cast<Scalar>(beam.lambda)) / hh;
					if (force > static_cast<Scalar>(beam.peakForce))
						beam.peakForce = static_cast<float>(force);
				}
			}

			// Contact projection against the planes cached this step. The node is
			// a sphere query, not a Jolt body, so the push is positional; the
			// collider it hit receives the equal-and-opposite momentum, measured
			// as the correction * mass / h. Applying it per substep keeps the
			// transfer independent of kSubSteps, like the drive forces.
			for (Active& e : active) {
				const size_t nodeCount = e.body->nodes.size();
				for (size_t nodeIndex = 0; nodeIndex < nodeCount; ++nodeIndex) {
					SoftBodyNode& node = e.body->nodes[nodeIndex];
					if (node.invMass <= 0.0f ||
						node.contactLimit < ve::Vec3::value_type(-1e29))
						continue;

					// Push out exactly the penetration. An extra skin would be
					// re-applied every substep, and dividing that by h turns it into
					// a constant outward velocity -- a resting body would buzz.
					const Scalar penetration =
						node.contactLimit - glm::dot(node.contactNormal, node.position);
					if (penetration <= Scalar(-kContactSlop))
						continue;

					// The velocity pass handles a node resting on the plane too, so
					// the plane is recorded before the penetration check. A car-car
					// contact from this substep takes precedence.
					SubstepContact& record = e.contactRecord[nodeIndex];
					if (!record.valid) {
						record.normal = node.contactNormal;
						record.surface = nullptr;
						record.valid = true;
					}
					if (penetration <= Scalar(0))
						continue;

					const ve::Vec3 separation = node.contactNormal * penetration;
					node.position += separation;
					// Separation must not surface as velocity: a correction carried
					// into `previous` is what used to launch the node out of the
					// other body every substep. Friction below is the exception.
					node.previous += separation;

					const ve::Vec3 displacement = node.position - node.previous;
					const ve::Vec3 tangential = displacement -
						node.contactNormal * glm::dot(displacement, node.contactNormal);
					const ve::Vec3 drag = tangential * static_cast<Scalar>(kFriction);
					node.position -= drag;

					const uint32_t hitBody = e.contactBodies[nodeIndex];
					if (hitBody == kNoBody)
						continue;
					const Scalar mass = Scalar(1) / static_cast<Scalar>(node.invMass);
					const ve::Vec3 correction = separation - drag;
					contacts.pushBack(hitBody, node.position, -correction * (mass * invH));
				}
			}

			// Velocities come straight from the substep displacement. Because every
			// positional contact correction also moved `previous`, what is left
			// here is integrated motion only -- no contact energy.
			for (Active& e : active) {
				for (SoftBodyNode& node : e.body->nodes)
					node.velocity = (node.position - node.previous) * invH;
			}

			// Velocity-level contact, restitution 0: remove the approaching normal
			// velocity at the deepest surface each node touched. Without it a
			// corrected node keeps its inbound speed and is pushed out again on
			// every substep -- that mutual push is the two-car buzz and the reason
			// the surfaces keep grinding through each other.
			for (Active& e : active) {
				const size_t nodeCount = e.body->nodes.size();
				for (size_t nodeIndex = 0; nodeIndex < nodeCount; ++nodeIndex) {
					const SubstepContact& contact = e.contactRecord[nodeIndex];
					if (!contact.valid)
						continue;
					SoftBodyNode& node = e.body->nodes[nodeIndex];
					if (node.invMass <= 0.0f)
						continue;

					SoftBodyNode* n0 = nullptr;
					SoftBodyNode* n1 = nullptr;
					SoftBodyNode* n2 = nullptr;
					ve::Vec3 surfaceVelocity(0.0);
					Scalar wSum = static_cast<Scalar>(node.invMass);
					if (contact.surface) {
						n0 = &contact.surface->nodes[contact.a];
						n1 = &contact.surface->nodes[contact.b];
						n2 = &contact.surface->nodes[contact.c];
						surfaceVelocity = n0->velocity * contact.wa +
										  n1->velocity * contact.wb +
										  n2->velocity * contact.wc;
						wSum += contact.wa * contact.wa * static_cast<Scalar>(n0->invMass) +
								contact.wb * contact.wb * static_cast<Scalar>(n1->invMass) +
								contact.wc * contact.wc * static_cast<Scalar>(n2->invMass);
					}
					const Scalar approach =
						glm::dot(node.velocity - surfaceVelocity, contact.normal);
					if (approach >= Scalar(0) || !(wSum > Scalar(1e-12)))
						continue;

					const Scalar impulse = -approach / wSum;
					node.velocity += contact.normal * (impulse * static_cast<Scalar>(node.invMass));
					if (!n0)
						continue;
					n0->velocity -= contact.normal *
						(impulse * (contact.wa * static_cast<Scalar>(n0->invMass)));
					n1->velocity -= contact.normal *
						(impulse * (contact.wb * static_cast<Scalar>(n1->invMass)));
					n2->velocity -= contact.normal *
						(impulse * (contact.wc * static_cast<Scalar>(n2->invMass)));
				}
			}

			// Per-substep share of the frame damping, then write the velocity back
			// into `previous` so the next prediction differentiates it.
			for (Active& e : active) {
				const Scalar retention = e.retention;
				for (SoftBodyNode& node : e.body->nodes) {
					node.velocity *= retention;
					node.previous = node.position - node.velocity * h;
				}
			}
		}

		// Plasticity and fracture, once per frame on the settled lattice so a single
		// impact leaves a dent rather than chattering across substeps.
		for (Active& e : active) {
			SoftBodyComponent& body = *e.body;
			const float yieldRatio = std::max(body.yieldRatio, 0.0f);
			const float breakRatio = std::max(body.breakRatio, yieldRatio + 1e-4f);
			const float breakForce = std::max(body.breakForce, 0.0f);
			const bool forceBreak = breakForce > 0.0f;
			// XPBD force scales with node mass, so an absolute threshold would mean
			// something else on a sparse lattice. The authored value is per
			// kilogram of node mass, i.e. the separation acceleration a beam
			// sustains before it snaps.
			const float nodeMass = body.nodes.empty()
				? 0.0f
				: body.totalMass / static_cast<float>(body.nodes.size());
			const float beamBreakForce = breakForce * nodeMass;

			// Drop a node's support count; at zero it has no beams left, so freeze
			// it. Otherwise a snapped corner becomes a free particle that falls
			// away from the car -- and a wheel bound to it follows it away.
			const auto release = [&body](uint32_t nodeIndex) {
				SoftBodyNode& node = body.nodes[nodeIndex];
				if (node.intactBeams > 0 && --node.intactBeams == 0) {
					node.invMass = 0.0f;
					node.velocity = ve::Vec3(0.0);
					node.previous = node.position;
				}
			};
			const auto breakBeam = [&release](SoftBodyBeam& beam) {
				if (beam.broken)
					return;
				beam.broken = true;
				release(beam.a);
				release(beam.b);
			};

			// Part groups break as a unit: the sum of the group's beam forces past
			// its threshold detaches it whole, the way jbeam's breakGroup does.
			// Group 0 is "unassigned" and only ever breaks beam by beam.
			{
				uint32_t groupCount = static_cast<uint32_t>(body.groupStrength.size());
				for (const SoftBodyBeam& beam : body.beams)
					groupCount = std::max(groupCount, static_cast<uint32_t>(beam.group) + 1u);

				if (groupCount > 1) {
					std::vector<float> groupForce(groupCount, 0.0f);
					// Threshold the group would reach if each of its beams were at
					// its own limit; a group is an attachment set, so that sum is
					// the "joint lets go" force unless the asset says otherwise.
					std::vector<float> groupLimit(groupCount, 0.0f);
					for (const SoftBodyBeam& beam : body.beams) {
						if (beam.broken || beam.group == 0)
							continue;
						groupForce[beam.group] += beam.peakForce;
						groupLimit[beam.group] += beamBreakForce * beam.strengthScale;
					}
					for (uint32_t group = 1; group < groupCount; ++group) {
						const float threshold = group < body.groupStrength.size() &&
												body.groupStrength[group] > 0.0f
							? body.groupStrength[group]
							: groupLimit[group];
						if (threshold <= 0.0f || groupForce[group] <= threshold)
							continue;
						for (SoftBodyBeam& beam : body.beams) {
							if (!beam.broken && beam.group == group)
								breakBeam(beam);
						}
					}
				}
			}

			for (SoftBodyBeam& beam : body.beams) {
				if (beam.broken)
					continue;

				// Force is the primary threshold, like jbeam's beamStrength; the
				// strain cap stays as a backstop for a solve that could not pull a
				// stretched beam back in one frame. Seam beams carry a lower
				// strengthScale so a hit tears the joint before the part.
				if (forceBreak && beam.peakForce > beamBreakForce * beam.strengthScale) {
					breakBeam(beam);
					continue;
				}

				const ve::Vec3 delta = body.nodes[beam.b].position - body.nodes[beam.a].position;
				const float length = static_cast<float>(glm::length(delta));
				if (length < 1e-6f || beam.restLength < 1e-6f)
					continue;

				const float strain = length / beam.restLength - 1.0f;
				if (std::fabs(strain) > breakRatio) {
					breakBeam(beam);
					continue;
				}
				// Compression matters as much as tension: that is what makes an
				// impact dent the frame instead of only stretching it.
				if (std::fabs(strain) > yieldRatio)
					beam.restLength += (length - beam.restLength) * kYieldSpeed;
			}

			// The substeps have spent the external force channel; clear it so the
			// next fixed step starts clean (VehicleSystem only adds to it).
			for (SoftBodyNode& node : body.nodes)
				node.externalForce = ve::Vec3(0.0);

			// Fracture may have split the lattice; the transform and the wheels
			// follow the largest live component from here on.
			updateComponents(body);

			// Write the deformed chassis orientation back into the transform so the
			// chase camera (and anything else reading rotation) sees it. Only bodies
			// with a valid frame -- wheeled ones -- carry the frame nodes.
			glm::vec3 forward, up;
			if (computeSoftBodyChassisFrame(body, forward, up)) {
				body.frameForward = forward;
				body.frameUp = up;
				// Local axes: X = right, Y = up, Z = -forward (forward is -Z).
				const glm::vec3 right = glm::cross(forward, up);
				e.transform->rotation = glm::quat_cast(glm::mat3(right, up, -forward));
			}

			// Main-component centroid only: a detached half must not drag the car.
			ve::Vec3 center(0.0);
			size_t counted = 0;
			const bool haveLabels = body.componentLabel.size() == body.nodes.size();
			for (size_t i = 0; i < body.nodes.size(); ++i) {
				if (haveLabels && body.componentLabel[i] != body.mainComponent)
					continue;
				center += body.nodes[i].position;
				++counted;
			}
			if (counted == 0) {
				for (const SoftBodyNode& node : body.nodes)
					center += node.position;
				counted = body.nodes.size();
			}
			center /= static_cast<Scalar>(counted);

			e.transform->position = center;
			body.renderedCenter = center;
		}
	}

}
