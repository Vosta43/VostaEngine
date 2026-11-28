#pragma once

#include "Core/Core.h"
#include "Core/Types.h"
#include "Physics/SoftBodyCollisionAsset.h"

#include <glm.hpp>

namespace ve {

	class EntityRegistry;
	struct SoftBodyComponent;

	// The two-way coupling between the lattice and the rigid world. PhysicsWorld
	// implements it over Jolt; the abstraction keeps the Jolt headers on the far
	// side of the pimpl that game modules already compile against.
	class SoftBodyContactQuery {
	public:
		virtual ~SoftBodyContactQuery() = default;

		// True when a sphere at worldPosition with `radius` overlaps a collider.
		// outNormal is the world-space direction to push the sphere along,
		// outDepth how far it must move, and outBody the entity owning the hit
		// collider (UINT32_MAX when unknown), which is what pushBack targets.
		virtual bool deepestContact(const Vec3& worldPosition, float radius,
									Vec3& outNormal, float& outDepth, uint32_t& outBody) const = 0;

		// Equal-and-opposite reaction: the node was moved out of `body`, so the
		// body receives the matching momentum at the contact point. Static and
		// kinematic bodies ignore it.
		virtual void pushBack(uint32_t body, const Vec3& worldPoint,
							  const Vec3& impulse) const = 0;
	};

	// CPU XPBD solver for every SoftBodyComponent in a registry. Owned by
	// PhysicsWorld so it advances in the same fixed step as the rigid bodies.
	// Nodes are not Jolt bodies: the world pushes them and they push back through
	// SoftBodyContactQuery::pushBack, so a car can shove a crate or press on a
	// stack. Two soft bodies collide as each other's node spheres against the
	// lattice's collision triangles.
	class VE_API SoftBodySystem {
	public:
		void step(EntityRegistry& registry, float fixedDelta, const glm::vec3& gravity,
				  const SoftBodyContactQuery& contacts);

		// Editor preview: rebuild each body's lattice from its authored transform so
		// debug drawing has nodes and beams. No simulation state advances, and it is
		// safe to call every frame -- the editor does not step physics.
		void buildRestPose(EntityRegistry& registry);
	};

	// Chassis orientation from the lattice's outermost face-centre nodes: the -Z
	// face centre gives forward, the +X face centre gives right, and up is their
	// cross product. The full half-extent on each axis gives long lever arms, so
	// node jitter does not tilt the frame. Returns false when the nodes are
	// missing or degenerate; the outputs are left untouched in that case.
	VE_API bool computeSoftBodyChassisFrame(const SoftBodyComponent& body,
											glm::vec3& outForward, glm::vec3& outUp);

}
