#pragma once

#include "Core/Core.h"
#include "Core/Types.h"

#include <glm.hpp>
#include <gtc/quaternion.hpp>

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace ve {

	class EntityRegistry;
	struct SoftBodyComponent;

	// A wheel body to create, in world (chart) space. The body is a cylinder whose
	// axle is its local X; rotation should be the chassis basis so the axle lines
	// up with the car.
	struct PhysicsWheelDesc {
		Vec3 position{ 0.0 };
		glm::quat rotation{ 1.0f, 0.0f, 0.0f, 0.0f };
		float radius = 0.35f;
		float halfWidth = 0.175f;
		float mass = 24.0f;
	};

	// The wheel side of the rigid world. PhysicsWorld implements it over Jolt so
	// the Jolt headers stay behind the pimpl that game modules compile against.
	// Handles are opaque and only valid for the world that issued them.
	class VehicleHost {
	public:
		virtual ~VehicleHost() = default;

		// Closest hit along `direction` within maxDistance, ignoring every wheel
		// body: the suspension ray must see the ground, not the tyre it belongs to.
		virtual bool raycastGround(const Vec3& origin, const glm::vec3& direction,
								   float maxDistance, Vec3& outPoint,
								   glm::vec3& outNormal) const = 0;

		virtual uint64_t createWheel(const PhysicsWheelDesc& desc) = 0;
		virtual void destroyWheel(uint64_t handle) = 0;
		virtual bool wheelPose(uint64_t handle, Vec3& outPosition,
							   glm::quat& outRotation) const = 0;
		virtual glm::vec3 wheelLinearVelocity(uint64_t handle) const = 0;
		virtual void wheelAddForce(uint64_t handle, const glm::vec3& force) = 0;
		virtual void wheelAddImpulse(uint64_t handle, const glm::vec3& impulse) = 0;
		virtual void wheelSetRotation(uint64_t handle, const glm::quat& rotation) = 0;
		virtual void wheelSetAngularVelocity(uint64_t handle, const glm::vec3& omega) = 0;
		// A strut wheel is created frictionless because the tyre model owns the
		// tangential force; a wheel that leaves the car gets friction back so it
		// rolls on its own.
		virtual void wheelSetFriction(uint64_t handle, float friction) = 0;
	};

	// Strut wheels for every SoftBodyComponent in a registry. Runs once per fixed
	// step before the rigid world advance, so the wheel body and the chassis
	// nodes feel their equal-and-opposite reactions over the same interval. The
	// wheel bodies rest on the ground through Jolt, the strut couples them to the
	// lattice with a spring and a velocity constraint, and the tyre forces --
	// lateral from the slip angle, longitudinal from the wheel's own slip -- are
	// spread over the chassis nodes the solver consumes later in the same step.
	class VE_API VehicleSystem {
	public:
		void step(EntityRegistry& registry, float fixedDelta, VehicleHost& host);

	private:
		// A wheel's reaction is shared over these chassis nodes by these weights:
		// the four anchors it is bound to weigh 3.3 kg, and the wheel does not.
		struct WheelSpreadNode {
			uint32_t node = 0;
			float weight = 0.0f;
		};

		// One entity's four wheel bodies, recreated when the lattice is rebuilt or
		// the wheel geometry changes.
		struct WheelSet {
			uint64_t handles[4] = { 0, 0, 0, 0 };
			uint64_t topologyKey = 0;
			uint32_t generation = 0;
			float radius = 0.0f;
			float halfWidth = 0.0f;
			float mass = 0.0f;
			std::vector<WheelSpreadNode> spread[4];
			// Latched once the wheel's anchors leave the main lattice; the body is
			// still owned (and destroyed) by this set but is no longer driven.
			bool released[4] = { false, false, false, false };
		};

		static void buildSpread(const SoftBodyComponent& body, const ve::Vec3& hub,
								std::vector<WheelSpreadNode>& out);
		static void createWheels(SoftBodyComponent& body, uint32_t generation,
								 VehicleHost& host, WheelSet& out);
		static void destroyWheels(WheelSet& set, VehicleHost& host);
		static void stepWheels(SoftBodyComponent& body, WheelSet& set,
							   float fixedDelta, VehicleHost& host);

		std::unordered_map<uint32_t, WheelSet> m_wheels;
	};

}
