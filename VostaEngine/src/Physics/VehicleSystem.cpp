#include "vepch.h"
#include "VehicleSystem.h"

#include "Physics/SoftBodySystem.h"
#include "Scene/Components.h"
#include "Scene/EntityRegistry.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace ve {

	namespace {

		// Steering approaches the driver's target at this rate, so a full-lock press
		// does not snap the front wheels sideways.
		constexpr float kSteerRate = 3.0f;
		// Added to |v_long| before the slip angle, so a parked car's lateral force
		// stays finite instead of dividing by a near-zero forward speed.
		constexpr float kSlipSoftening = 0.5f;
		// Slip angle at which the lateral force reaches mu*N. Below it the tire is in
		// its linear range; above it the friction circle saturates and the car slides.
		constexpr float kSlipAngleSaturation = 0.2f;
		// Slip speed (tread speed minus ground travel) at which the longitudinal
		// force reaches mu*N, and with it the stiffness of the wheel's spin
		// feedback: lower means more wheelspin before the tyre bites.
		constexpr float kSlipSpeedSaturation = 1.5f;
		// Keeps grip from vanishing when the chassis frame up and the contact normal
		// disagree (a wheel leaning against a wall).
		constexpr float kMinNormalFraction = 0.2f;
		// Solid-cylinder inertia about the axle (I = 0.5 m r^2), and a sanity cap
		// of 200 rad/s -- about 70 m/s of tread speed at R = 0.35.
		constexpr float kWheelInertiaFactor = 0.5f;
		constexpr float kMaxSpinRate = 200.0f;
		// Upper bound for the spin substeps; the count is picked from the wheel's
		// time constant, since a light wheel on a stiff tyre converges far faster
		// than 60 Hz while a heavy one is fine in a single step.
		constexpr int kMaxSpinSubSteps = 32;
		// The accumulated roll angle is wrapped to this so it stays a small float.
		constexpr float kTwoPi = 6.28318530718f;

		// Suspension travel limits, as a fraction of the rest length, and the
		// Baumgarte gains of the bump/droop stops and of the strut's perpendicular
		// lock. Both are velocity constraints rather than stiff springs, so they
		// cannot pump energy into the pair the way a very stiff spring would.
		constexpr float kBumpStopFraction = 0.2f;
		constexpr float kStopBias = 0.4f;
		constexpr float kStrutBias = 0.2f;

		// The ground probe reaches this much past the tyre radius, so a wheel just
		// leaving the ground still reports a normal; tyre forces need the hit to be
		// within the tyre itself (plus a small tolerance).
		constexpr float kProbeMargin = 0.05f;
		constexpr float kGroundTolerance = 0.03f;

		// A corner's reactions are shared over this radius of the chassis with a
		// 1/(d^2 + falloff) weight; its four anchor nodes weigh 3.3 kg in total.
		constexpr float kReactionRadius = 1.2f;
		constexpr float kReactionFalloff = 0.6f;

		glm::vec3 toVec3(const ve::Vec3& v) {
			return glm::vec3(static_cast<float>(v.x), static_cast<float>(v.y),
							 static_cast<float>(v.z));
		}

	}

	void VehicleSystem::buildSpread(const SoftBodyComponent& body, const ve::Vec3& hub,
									std::vector<WheelSpreadNode>& out) {
		out.clear();

		const glm::vec3 center = toVec3(hub);
		const float radiusSq = kReactionRadius * kReactionRadius;
		float total = 0.0f;
		for (size_t i = 0; i < body.nodes.size(); ++i) {
			const SoftBodyNode& node = body.nodes[i];
			if (node.invMass <= 0.0f)
				continue;
			const glm::vec3 delta = toVec3(node.restPosition) - center;
			const float distanceSq = glm::dot(delta, delta);
			if (distanceSq > radiusSq)
				continue;
			const float weight = 1.0f / (distanceSq + kReactionFalloff);
			WheelSpreadNode entry;
			entry.node = static_cast<uint32_t>(i);
			entry.weight = weight;
			out.push_back(entry);
			total += weight;
		}

		if (total <= 0.0f) {
			out.clear();
			return;
		}
		for (WheelSpreadNode& entry : out)
			entry.weight /= total;
	}

	void VehicleSystem::createWheels(SoftBodyComponent& body, uint32_t generation,
									 VehicleHost& host, WheelSet& out) {
		using Scalar = ve::Vec3::value_type;

		glm::vec3 forward = body.frameForward;
		glm::vec3 up = body.frameUp;
		computeSoftBodyChassisFrame(body, forward, up);
		const glm::quat chassisRotation =
			glm::quat_cast(glm::mat3(glm::cross(forward, up), up, -forward));

		const float radius = std::max(body.wheelRadius, 0.02f);
		const float restLength = std::max(body.suspensionRest, 0.02f);

		out = WheelSet{};
		out.topologyKey = body.builtTopologyKey;
		out.generation = generation;
		out.radius = radius;
		out.halfWidth = std::max(body.wheelWidth, 0.05f) * 0.5f;
		out.mass = std::max(body.wheelMass, 1.0f);

		// The lattice's node centroid is a coarse stand-in for the strut mount; only
		// its horizontal offset from the authored wheel centre is slid onto it. The
		// height is left as the lattice gives it, so the body's ground clearance is
		// unchanged and the springs keep carrying the car.
		const glm::quat bindRotation = body.bindRotation;
		const glm::quat relRotation = chassisRotation * glm::conjugate(bindRotation);
		const glm::vec3 bindUp = bindRotation * glm::vec3(0.0f, 1.0f, 0.0f);

		for (int i = 0; i < 4; ++i) {
			SoftBodyWheel& wheel = body.wheels[i];
			ve::Vec3 hub(0.0);
			ve::Vec3 bindHub(0.0);
			for (int k = 0; k < 4; ++k) {
				const Scalar weight = static_cast<Scalar>(wheel.weights[k]);
				hub += body.nodes[wheel.nodes[k]].position * weight;
				bindHub += body.nodes[wheel.nodes[k]].restPosition * weight;
			}

			const glm::vec3 delta = toVec3(wheel.bindCenter - bindHub);
			const glm::vec3 lateral = delta - bindUp * glm::dot(delta, bindUp);
			const ve::Vec3 mount = hub + ve::Vec3(relRotation * lateral);

			// Spawn with the strut at rest length, so the spring starts unloaded and
			// the wheel hangs under its arch.
			PhysicsWheelDesc desc;
			desc.position = mount - ve::Vec3(up) * static_cast<Scalar>(restLength);
			desc.rotation = chassisRotation;
			desc.radius = radius;
			desc.halfWidth = out.halfWidth;
			desc.mass = out.mass;

			wheel.bodyHandle = host.createWheel(desc);
			wheel.hub = mount;
			wheel.center = desc.position;
			wheel.rotation = chassisRotation;
			wheel.spin = 0.0f;
			wheel.spinRate = 0.0f;
			out.handles[i] = wheel.bodyHandle;

			// Measured from the bind pose so enabling wheels mid-play still shares
			// the load over the same nodes.
			buildSpread(body, bindHub, out.spread[i]);
		}
	}

	void VehicleSystem::destroyWheels(WheelSet& set, VehicleHost& host) {
		for (uint64_t& handle : set.handles) {
			if (handle != 0)
				host.destroyWheel(handle);
			handle = 0;
		}
	}

	void VehicleSystem::step(EntityRegistry& registry, float fixedDelta, VehicleHost& host) {
		if (fixedDelta <= 0.0f)
			return;

		std::vector<uint32_t> seen;

		for (uint32_t entityId : registry.group<SoftBodyComponent, TransformComponent>()) {
			SoftBodyComponent& body = registry.get<SoftBodyComponent>(entityId);
			const uint32_t generation = registry.getEntity(entityId).m_generation;
			const bool wanted = body.initialized && body.enableWheels && body.wheels.size() == 4;

			auto set = m_wheels.find(entityId);
			if (!wanted) {
				if (set != m_wheels.end()) {
					destroyWheels(set->second, host);
					m_wheels.erase(set);
				}
				continue;
			}

			const bool stale = set != m_wheels.end() &&
				(set->second.topologyKey != body.builtTopologyKey ||
				 set->second.generation != generation ||
				 set->second.radius != std::max(body.wheelRadius, 0.02f) ||
				 set->second.halfWidth != std::max(body.wheelWidth, 0.05f) * 0.5f ||
				 set->second.mass != std::max(body.wheelMass, 1.0f));
			if (set == m_wheels.end() || stale) {
				if (set != m_wheels.end()) {
					destroyWheels(set->second, host);
					m_wheels.erase(set);
				}
				WheelSet created;
				createWheels(body, generation, host, created);
				set = m_wheels.emplace(entityId, created).first;
			}

			seen.push_back(entityId);
			stepWheels(body, set->second, fixedDelta, host);
		}

		for (auto it = m_wheels.begin(); it != m_wheels.end();) {
			if (std::find(seen.begin(), seen.end(), it->first) == seen.end()) {
				destroyWheels(it->second, host);
				it = m_wheels.erase(it);
			}
			else {
				++it;
			}
		}
	}

	void VehicleSystem::stepWheels(SoftBodyComponent& body, WheelSet& set,
								   float fixedDelta, VehicleHost& host) {
		using Scalar = ve::Vec3::value_type;

		// The solver clears externalForce after it consumes it; this pass only
		// adds. Its own frame helper keeps the last good axes when a crash has
		// folded the reference nodes onto each other.
		computeSoftBodyChassisFrame(body, body.frameForward, body.frameUp);
		const glm::vec3 forward = body.frameForward;
		const glm::vec3 up = body.frameUp;
		const glm::vec3 right = glm::cross(forward, up);
		const glm::quat chassisRotation = glm::quat_cast(glm::mat3(right, up, -forward));

		// The strut mount rides the chassis as a lateral offset from the node
		// centroid, so the wheel stays under its authored arch as the lattice
		// deforms without moving the body's height.
		const glm::quat bindRotation = body.bindRotation;
		const glm::quat relRotation = chassisRotation * glm::conjugate(bindRotation);
		const glm::vec3 bindUp = bindRotation * glm::vec3(0.0f, 1.0f, 0.0f);

		const float radius = std::max(body.wheelRadius, 0.02f);
		const float restLength = std::max(body.suspensionRest, 0.02f);
		const float minLength = restLength * kBumpStopFraction;
		const float stiffness = std::max(body.suspensionStiffness, 0.0f);
		const float damping = std::max(body.suspensionDamping, 0.0f);
		const float friction = std::max(body.tireFriction, 0.0f);
		const float throttle = std::clamp(body.throttle, -1.0f, 1.0f);
		const float brake = std::clamp(body.brake, 0.0f, 1.0f);
		const float steerTarget = std::clamp(body.steer, -1.0f, 1.0f) *
								  glm::radians(std::max(body.maxSteerAngle, 0.0f));
		const float steerStep = kSteerRate * fixedDelta;
		const float invWheelMass = 1.0f / std::max(set.mass, 0.5f);

		int drivenCount = 0;
		for (const SoftBodyWheel& wheel : body.wheels)
			drivenCount += wheel.driven ? 1 : 0;
		const float driveTorquePerWheel = drivenCount > 0
			? throttle * std::max(body.driveTorque, 0.0f) / static_cast<float>(drivenCount)
			: 0.0f;
		const float brakeTorquePerWheel =
			brake * std::max(body.brakeTorque, 0.0f) * 0.25f;

		for (int w = 0; w < 4; ++w) {
			SoftBodyWheel& wheel = body.wheels[w];
			const uint64_t handle = set.handles[w];

			if (wheel.front)
				wheel.steer += std::clamp(steerTarget - wheel.steer, -steerStep, steerStep);
			else
				wheel.steer = 0.0f;

			// The hub follows the four bound nodes; the strut is measured from the
			// mount it implies, and its load is spread over the surrounding chassis.
			ve::Vec3 hub(0.0);
			ve::Vec3 bindHub(0.0);
			ve::Vec3 hubVelocity(0.0);
			for (int i = 0; i < 4; ++i) {
				const SoftBodyNode& node = body.nodes[wheel.nodes[i]];
				const Scalar weight = static_cast<Scalar>(wheel.weights[i]);
				hub += node.position * weight;
				bindHub += node.restPosition * weight;
				hubVelocity += node.velocity * weight;
			}
			const glm::vec3 delta = toVec3(wheel.bindCenter - bindHub);
			const glm::vec3 lateral = delta - bindUp * glm::dot(delta, bindUp);
			const ve::Vec3 mount = hub + ve::Vec3(relRotation * lateral);
			wheel.hub = mount;

			if (handle == 0)
				continue;

			ve::Vec3 wheelCenter(0.0);
			glm::quat wheelRotation(1.0f, 0.0f, 0.0f, 0.0f);
			if (!host.wheelPose(handle, wheelCenter, wheelRotation))
				continue;
			const glm::vec3 wheelVelocity = host.wheelLinearVelocity(handle);

			// A wheel whose anchors broke away is no longer a strut wheel: hand it
			// friction once and let Jolt own its pose from here on, so it rolls on
			// its own instead of being held in place by a forced orientation.
			if (set.released[w] || !wheel.attached) {
				if (!set.released[w]) {
					set.released[w] = true;
					host.wheelSetFriction(handle, friction);
					wheel.compression = 0.0f;
					wheel.normalForce = 0.0f;
					wheel.grounded = false;
				}
				wheel.center = wheelCenter;
				wheel.rotation = wheelRotation;
				continue;
			}

			// Live share: nodes that died or left the main body drop out and the
			// rest renormalize, so the total force the chassis sees is unchanged.
			const std::vector<WheelSpreadNode>& spread = set.spread[w];
			const bool haveLabels = body.componentLabel.size() == body.nodes.size() &&
									body.mainComponent != 0xFFFFFFFFu;
			const auto inMain = [&](uint32_t nodeIndex) {
				return !haveLabels ||
					   body.componentLabel[nodeIndex] == body.mainComponent;
			};

			float liveWeight = 0.0f;
			for (const WheelSpreadNode& entry : spread) {
				if (body.nodes[entry.node].invMass > 0.0f && inMain(entry.node))
					liveWeight += entry.weight;
			}

			float invMassSpread = 0.0f;
			if (liveWeight > 1e-6f) {
				for (const WheelSpreadNode& entry : spread) {
					const SoftBodyNode& node = body.nodes[entry.node];
					if (node.invMass <= 0.0f || !inMain(entry.node))
						continue;
					const float weight = entry.weight / liveWeight;
					invMassSpread += weight * weight * node.invMass;
				}
			}
			const bool coupled = liveWeight > 1e-6f;

			const auto share = [&](const glm::vec3& total) {
				if (!coupled)
					return;
				for (const WheelSpreadNode& entry : spread) {
					SoftBodyNode& node = body.nodes[entry.node];
					if (node.invMass <= 0.0f || !inMain(entry.node))
						continue;
					node.externalForce +=
						ve::Vec3(total) *
						static_cast<Scalar>(entry.weight / liveWeight);
				}
			};

			// Equal-and-opposite strut impulse: the chassis gets +impulse, the
			// wheel -impulse. Driven the same way the pair adds momentum and
			// anti-damps the constraint below.
			const auto applyPair = [&](const glm::vec3& impulse) {
				if (!coupled)
					return;
				host.wheelAddImpulse(handle, -impulse);
				share(impulse / fixedDelta);
			};

			// Strut length along the chassis up (positive while the wheel hangs
			// below the mount) and its rate of change.
			const float length = glm::dot(toVec3(mount - wheelCenter), up);
			const float compression = std::clamp(restLength - length, 0.0f,
												 std::max(restLength - minLength, 0.0f));
			const float relUpVelocity =
				glm::dot(toVec3(hubVelocity) - wheelVelocity, up);
			const float invMassSum = invWheelMass + invMassSpread;

			wheel.compression = compression;

			// Spring-damper along the strut: the chassis is pushed up, the wheel
			// down, so the ground reaction reaches the frame through the tyre and
			// the spring instead of a phantom normal force.
			const float springForce = std::max(0.0f, stiffness * compression -
													 damping * relUpVelocity);
			wheel.normalForce = springForce;
			if (springForce > 0.0f && coupled) {
				host.wheelAddForce(handle, -up * springForce);
				share(up * springForce);
			}

			// Telescoping strut: free along up, locked perpendicular to it. Cancel
			// the relative velocity in that plane and pull the position error back.
			const glm::vec3 relPosition = toVec3(wheelCenter - mount);
			const glm::vec3 perpError = relPosition - up * glm::dot(relPosition, up);
			const glm::vec3 relVelocity = wheelVelocity - toVec3(hubVelocity);
			const glm::vec3 perpVelocity = relVelocity - up * glm::dot(relVelocity, up);
			if (coupled && invMassSum > 1e-9f) {
				const glm::vec3 target =
					perpVelocity + perpError * (kStrutBias / fixedDelta);
				applyPair(target / invMassSum);
			}

			// Bump and droop stops: the same impulse pair along up, aimed at the
			// rate that closes the remaining travel this step.
			if (coupled && invMassSum > 1e-9f) {
				float targetRate = 0.0f;
				bool stopping = false;
				if (length < minLength) {
					targetRate = kStopBias * (minLength - length) / fixedDelta;
					stopping = relUpVelocity < targetRate;
				}
				else if (length > restLength) {
					targetRate = -kStopBias * (length - restLength) / fixedDelta;
					stopping = relUpVelocity > targetRate;
				}
				if (stopping)
					applyPair(up * ((targetRate - relUpVelocity) / invMassSum));
			}

			// Ground probe from the wheel centre. Wheel bodies are excluded from the
			// query, so this sees the road under the tyre, not the tyre itself.
			ve::Vec3 hitPoint(0.0);
			glm::vec3 hitNormal(0.0f, 1.0f, 0.0f);
			const bool hit = host.raycastGround(wheelCenter, -up, radius + kProbeMargin,
												hitPoint, hitNormal);
			const float groundDistance =
				hit ? glm::dot(toVec3(wheelCenter - hitPoint), up) : 0.0f;
			const bool grounded = hit && groundDistance <= radius + kGroundTolerance;
			wheel.grounded = grounded;
			if (grounded) {
				wheel.normal = hitNormal;
				wheel.contact = hitPoint;
			}

			// Wheel frame: steer about the chassis up, then roll about the axle.
			const glm::vec3 wheelForward = glm::angleAxis(-wheel.steer, up) * forward;
			const glm::vec3 side = glm::cross(up, wheelForward);
			const float longitudinalSpeed = glm::dot(wheelVelocity, wheelForward);
			const float lateralSpeed = glm::dot(wheelVelocity, side);

			// The lateral force still comes from the slip angle; the longitudinal
			// one comes from the wheel's own slip, so the tyre can spin up or lock
			// instead of always rolling at the ground speed.
			float grip = 0.0f;
			float lateralDemand = 0.0f;
			if (grounded) {
				const float normalFraction = std::max(glm::dot(up, hitNormal),
													  kMinNormalFraction);
				grip = friction * springForce * normalFraction;
				const float slipAngle = std::atan2(lateralSpeed,
												   std::fabs(longitudinalSpeed) + kSlipSoftening);
				lateralDemand = -std::clamp(slipAngle / kSlipAngleSaturation,
											-1.0f, 1.0f) * grip;
			}

			// Spin state. The contact patch travels at v_long + spinRate * radius, so
			// the tyre force opposes that slip and its reaction torque
			// (radius * force) pulls the spin back toward rolling. Drive and brake
			// are torques on the same inertia.
			const float inertia = kWheelInertiaFactor * set.mass * radius * radius;
			int substeps = 1;
			if (grounded) {
				const float slipStiffness = radius * radius * grip / kSlipSpeedSaturation;
				const float timeConstant = inertia / std::max(slipStiffness, 1e-6f);
				const float needed = fixedDelta / (0.25f * timeConstant);
				substeps = needed >= static_cast<float>(kMaxSpinSubSteps)
					? kMaxSpinSubSteps
					: std::max(1, static_cast<int>(std::ceil(needed)));
			}
			const float spinStep = fixedDelta / static_cast<float>(substeps);
			const float driveTorque = wheel.driven ? driveTorquePerWheel : 0.0f;
			float spinRate = wheel.spinRate;
			float longitudinalForce = 0.0f;
			float lateralForce = 0.0f;
			float longitudinalSum = 0.0f;
			float lateralSum = 0.0f;
			for (int sub = 0; sub < substeps; ++sub) {
				longitudinalForce = 0.0f;
				lateralForce = lateralDemand;
				if (grounded) {
					// Positive slip means the tread outruns the road (wheelspin), so
					// the tyre force is forward; a lock-up gives the opposite.
					const float slipSpeed = -(longitudinalSpeed + spinRate * radius);
					longitudinalForce = std::clamp(slipSpeed / kSlipSpeedSaturation,
												   -1.0f, 1.0f) * grip;

					// Friction circle: the combined longitudinal and lateral demand is
					// capped at mu*N, and both components scale together, so a hard
					// brake or a slide eats lateral grip instead of adding force.
					const float magnitude = std::sqrt(longitudinalForce * longitudinalForce +
													  lateralForce * lateralForce);
					if (magnitude > grip && magnitude > 1e-6f) {
						const float scale = grip / magnitude;
						longitudinalForce *= scale;
						lateralForce *= scale;
					}
				}
				longitudinalSum += longitudinalForce;
				lateralSum += lateralForce;

				// Positive about the axle rolls the wheel backwards, so a forward
				// drive torque is negative and the tyre reaction is positive.
				spinRate += (radius * longitudinalForce - driveTorque) / inertia * spinStep;

				// The brake can stop the wheel but never spin it the other way.
				if (brakeTorquePerWheel > 0.0f) {
					const float maxDelta = brakeTorquePerWheel / inertia * spinStep;
					if (std::fabs(spinRate) <= maxDelta)
						spinRate = 0.0f;
					else
						spinRate -= std::copysign(maxDelta, spinRate);
				}
			}
			spinRate = std::clamp(spinRate, -kMaxSpinRate, kMaxSpinRate);
			wheel.spinRate = spinRate;
			wheel.spin = std::fmod(wheel.spin + spinRate * fixedDelta, kTwoPi);

			// The substeps average out to the force the chassis receives, so its
			// impulse matches the reaction torque the wheel just integrated.
			const float invSubsteps = 1.0f / static_cast<float>(substeps);
			longitudinalForce = longitudinalSum * invSubsteps;
			lateralForce = lateralSum * invSubsteps;

			// The tyre pushes the lattice; the strut drags the wheel body along, so
			// the reaction does not need a second force on the wheel.
			if (longitudinalForce != 0.0f || lateralForce != 0.0f)
				share(wheelForward * longitudinalForce + side * lateralForce);

			const glm::quat steered = glm::angleAxis(-wheel.steer, up) * chassisRotation;
			const glm::vec3 axle = steered * glm::vec3(1.0f, 0.0f, 0.0f);
			const glm::quat spun = glm::angleAxis(wheel.spin, axle) * steered;
			host.wheelSetRotation(handle, spun);
			host.wheelSetAngularVelocity(handle, axle * spinRate);

			wheel.center = wheelCenter;
			wheel.rotation = spun;
		}
	}

}
