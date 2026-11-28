#include "vepch.h"
#include "PhysicsWorld.h"

#include "Core/Log.h"
#include "Physics/SoftBodySystem.h"
#include "Physics/VehicleSystem.h"
#include "Scene/Components.h"
#include "Scene/Entity.h"
#include "Scene/EntityRegistry.h"

#include <Jolt/Jolt.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemThreadPool.h>
#include <Jolt/Core/Memory.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayerInterfaceTable.h>
#include <Jolt/Physics/Collision/BroadPhase/ObjectVsBroadPhaseLayerFilterTable.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/NarrowPhaseQuery.h>
#include <Jolt/Physics/Collision/ObjectLayerPairFilterTable.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/CylinderShape.h>
#include <Jolt/Physics/Collision/Shape/HeightFieldShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/RegisterTypes.h>

#include <algorithm>
#include <unordered_map>
#include <vector>

namespace ve {

	namespace {

		constexpr float kFixedStep = 1.0f / 60.0f;
		constexpr int kMaxSubSteps = 4;
		constexpr float kMaxFrameDelta = 0.1f;

		namespace Layers {
			constexpr JPH::ObjectLayer NonMoving = 0;
			constexpr JPH::ObjectLayer Moving = 1;
			// Wheel bodies share the moving broadphase layer but get their own
			// object layer so the soft-body sphere query and the suspension ray can
			// exclude them. A car's chassis nodes must not collide with its tyres.
			constexpr JPH::ObjectLayer Wheel = 2;
			constexpr JPH::uint Count = 3;
		}

		class IgnoreWheelsFilter : public JPH::ObjectLayerFilter {
		public:
			bool ShouldCollide(JPH::ObjectLayer inLayer) const override {
				return inLayer != Layers::Wheel;
			}
		};

		namespace BroadPhaseLayers {
			const JPH::BroadPhaseLayer NonMoving{ 0 };
			const JPH::BroadPhaseLayer Moving{ 1 };
			constexpr JPH::uint Count = 2;
		}

		// Base-class construction guarantees the Jolt allocator/factory exist
		// before any member that allocates through them.
		struct JoltBoot {
			JoltBoot() {
				static const bool initialized = [] {
					JPH::RegisterDefaultAllocator();
					JPH::Factory::sInstance = new JPH::Factory();
					JPH::RegisterTypes();
					return true;
				}();
				(void)initialized;
			}
		};

		// Jolt's layer interfaces are non-copyable, and
		// ObjectVsBroadPhaseLayerFilterTable snapshots both tables when it is
		// constructed. Configuring them in a base class guarantees that happens
		// before the derived member built from them, which a constructor body
		// cannot do.
		struct LayerSetup {
			LayerSetup() {
				broadPhaseLayerInterface.MapObjectToBroadPhaseLayer(Layers::NonMoving, BroadPhaseLayers::NonMoving);
				broadPhaseLayerInterface.MapObjectToBroadPhaseLayer(Layers::Moving, BroadPhaseLayers::Moving);
				broadPhaseLayerInterface.MapObjectToBroadPhaseLayer(Layers::Wheel, BroadPhaseLayers::Moving);
				objectLayerPairFilter.EnableCollision(Layers::NonMoving, Layers::Moving);
				objectLayerPairFilter.EnableCollision(Layers::Moving, Layers::Moving);
				objectLayerPairFilter.EnableCollision(Layers::Wheel, Layers::NonMoving);
				objectLayerPairFilter.EnableCollision(Layers::Wheel, Layers::Moving);
				objectLayerPairFilter.EnableCollision(Layers::Wheel, Layers::Wheel);
			}

			JPH::BroadPhaseLayerInterfaceTable broadPhaseLayerInterface{ Layers::Count, BroadPhaseLayers::Count };
			JPH::ObjectLayerPairFilterTable objectLayerPairFilter{ Layers::Count };
		};

		JPH::RefConst<JPH::Shape> makeShape(const RigidBodyComponent& component) {
			const float radius = std::max(component.radius, 0.001f);
			switch (component.shape) {
			case 1:
				return new JPH::SphereShape(radius);
			case 2:
				return new JPH::CapsuleShape(std::max(component.halfHeight, 0.001f), radius);
			default: {
				const JPH::Vec3 halfExtents(std::max(component.halfExtents.x, 0.001f),
											std::max(component.halfExtents.y, 0.001f),
											std::max(component.halfExtents.z, 0.001f));
				return new JPH::BoxShape(halfExtents);
			}
			}
		}

	}

	struct PhysicsWorld::Impl : private JoltBoot, private LayerSetup, public SoftBodyContactQuery,
								public VehicleHost {
		struct BodyEntry {
			JPH::BodyID id;
			uint32_t generation = 0;
			JPH::EMotionType motionType = JPH::EMotionType::Static;
		};

		// Terrain has no RigidBodyComponent: the tile's own CPU height field is the
		// collider, so it is rebuilt whenever the tile's mesh-build key changes.
		struct TerrainBodyEntry {
			JPH::BodyID id;
			uint32_t generation = 0;
			uint64_t key = 0;
		};

		explicit Impl(const Vec3& inOrigin)
			: objectVsBroadPhaseLayerFilter(broadPhaseLayerInterface, BroadPhaseLayers::Count,
											objectLayerPairFilter, Layers::Count) {
			physicsSystem.Init(1024, 0, 1024, 1024, broadPhaseLayerInterface,
							   objectVsBroadPhaseLayerFilter, objectLayerPairFilter);
			physicsSystem.SetGravity(JPH::Vec3(0.0f, -9.81f, 0.0f));
			bodyInterface = &physicsSystem.GetBodyInterface();
			origin = inOrigin;

			querySettings.mMaxSeparationDistance = 0.0f;
			// A node that sank through a height field in one step must still be
			// pushed back out; with the default it would report no contact from
			// below and fall forever.
			querySettings.mBackFaceMode = JPH::EBackFaceMode::CollideWithBackFaces;
		}

		void syncBodies(EntityRegistry& registry) {
			reconcile(registry);

			if (bodiesAdded) {
				physicsSystem.OptimizeBroadPhase();
				bodiesAdded = false;
			}
		}

		void step(EntityRegistry& registry, float deltaTime) {
			syncBodies(registry);

			accumulator += std::clamp(deltaTime, 0.0f, kMaxFrameDelta);

			int steps = 0;
			while (accumulator >= kFixedStep && steps < kMaxSubSteps) {
				syncKinematic(registry);

				// The strut reads the previous wheel pose and leaves
				// equal-and-opposite reactions on the wheel body and the chassis
				// nodes. It has to run before the rigid step so both halves advance
				// over the same interval.
				vehicles.step(registry, kFixedStep, *this);

				physicsSystem.Update(kFixedStep, 1, &tempAllocator, &jobSystem);

				// Soft bodies are not Jolt bodies, so they advance right after the
				// rigid world settles and query it for contacts. Their external
				// forces were written above and are consumed in this same step.
				const JPH::Vec3 joltGravity = physicsSystem.GetGravity();
				softBodies.step(registry, kFixedStep,
								glm::vec3(joltGravity.GetX(), joltGravity.GetY(), joltGravity.GetZ()),
								*this);

				accumulator -= kFixedStep;
				++steps;
			}

			if (steps > 0)
				writeBack(registry);

			if (steps == kMaxSubSteps)
				accumulator = 0.0f;
		}

		BodyEntry* find(uint32_t entityId) {
			auto it = bodies.find(entityId);
			return it == bodies.end() ? nullptr : &it->second;
		}

		const BodyEntry* find(uint32_t entityId) const {
			auto it = bodies.find(entityId);
			return it == bodies.end() ? nullptr : &it->second;
		}

		const JPH::BodyID* findWheel(uint64_t handle) const {
			auto it = wheelBodies.find(handle);
			return it == wheelBodies.end() || it->second.IsInvalid() ? nullptr : &it->second;
		}

		static JPH::RVec3 toPhysics(const Vec3& position, const Vec3& worldOrigin) {
			return JPH::RVec3(static_cast<float>(position.x - worldOrigin.x),
							  static_cast<float>(position.y - worldOrigin.y),
							  static_cast<float>(position.z - worldOrigin.z));
		}

		static JPH::Quat toPhysics(const glm::quat& rotation) {
			return JPH::Quat(rotation.x, rotation.y, rotation.z, rotation.w);
		}

		// EntityRegistry has no destroy hook, so bodies follow components by
		// reconciliation: no component means no body, and a reused slot (new
		// generation) rebuilds the body.
		void reconcile(EntityRegistry& registry) {
			for (uint32_t entityId : registry.view<RigidBodyComponent>()) {
				if (!registry.has<TransformComponent>(entityId))
					continue;

				const uint32_t generation = registry.getEntity(entityId).m_generation;
				auto it = bodies.find(entityId);
				if (it != bodies.end()) {
					if (it->second.generation == generation)
						continue;
					destroyBody(it->second);
					bodies.erase(it);
				}

				createBody(entityId, registry.get<RigidBodyComponent>(entityId),
						   registry.get<TransformComponent>(entityId), generation);
			}

			for (auto it = bodies.begin(); it != bodies.end(); ) {
				if (!registry.has<RigidBodyComponent>(it->first)) {
					destroyBody(it->second);
					it = bodies.erase(it);
				}
				else {
					++it;
				}
			}

			reconcileTerrain(registry);
		}

		// Mirrors TerrainTile::tileWorldSize: a tile spans (res - 1) samples wide,
		// one sample per tileSize of world space.
		void reconcileTerrain(EntityRegistry& registry) {
			const TerrainSystemComponent* system = nullptr;
			for (uint32_t systemEntity : registry.view<TerrainSystemComponent>()) {
				system = &registry.get<TerrainSystemComponent>(systemEntity);
				break;
			}

			if (!system) {
				clearTerrainBodies();
				return;
			}

			for (uint32_t entityId : registry.view<TerrainComponent>()) {
				const TerrainComponent& component = registry.get<TerrainComponent>(entityId);
				const uint32_t generation = registry.getEntity(entityId).m_generation;

				// Jolt needs at least two blocks per edge (2 * mBlockSize samples).
				const int resolution = component.heightRes;
				if (resolution < 4 ||
					component.heightField.size() < static_cast<size_t>(resolution) * resolution) {
					destroyTerrainBodyOf(entityId);
					continue;
				}

				const uint64_t key = component.builtKey;
				auto it = terrainBodies.find(entityId);
				if (it != terrainBodies.end()) {
					if (it->second.generation == generation && it->second.key == key)
						continue;
					destroyTerrainBody(it->second);
					terrainBodies.erase(it);
				}

				createTerrainBody(entityId, component, *system, generation, key);
			}

			for (auto it = terrainBodies.begin(); it != terrainBodies.end(); ) {
				if (!registry.has<TerrainComponent>(it->first)) {
					destroyTerrainBody(it->second);
					it = terrainBodies.erase(it);
				}
				else {
					++it;
				}
			}
		}

		void createTerrainBody(uint32_t entityId, const TerrainComponent& component,
							   const TerrainSystemComponent& system,
							   uint32_t generation, uint64_t key) {
			const int resolution = component.heightRes;
			const float tileSize = system.tileSize > 0.0f ? system.tileSize : 1.0f;
			const float heightScale = std::max(system.heightScale, 0.0001f);

			// Jolt stores the field as samples[z * res + x]; the terrain's grid is
			// laid out x * res + z, so the transpose is unavoidable.
			std::vector<float> samples(static_cast<size_t>(resolution) * resolution);
			for (int x = 0; x < resolution; ++x) {
				const float* column = component.heightField.data() + static_cast<size_t>(x) * resolution;
				for (int z = 0; z < resolution; ++z)
					samples[static_cast<size_t>(z) * resolution + x] = column[z];
			}

			JPH::HeightFieldShapeSettings shapeSettings(
				samples.data(), JPH::Vec3::sZero(),
				JPH::Vec3(tileSize, heightScale, tileSize),
				static_cast<JPH::uint32>(resolution));
			// The default 8 bits is enough to make a vehicle visibly sag into the
			// ground; 16 bits costs 2 bytes per sample.
			shapeSettings.mBitsPerSample = 16;

			JPH::ShapeSettings::ShapeResult result = shapeSettings.Create();
			if (result.HasError()) {
				VE_CORE_ERROR_PRINT("Physics: terrain height field failed: %s",
									result.GetError().c_str());
				// Keyed anyway, so the same broken tile is not rebuilt every step.
				terrainBodies[entityId] = TerrainBodyEntry{ JPH::BodyID(), generation, key };
				return;
			}

			const float worldSize = static_cast<float>(resolution - 1) * tileSize;
			const Vec3 tileOrigin(static_cast<double>(component.tileCoord.x) * worldSize, 0.0,
								  static_cast<double>(component.tileCoord.y) * worldSize);

			JPH::BodyCreationSettings bodySettings(
				result.Get(), toPhysics(tileOrigin, origin), JPH::Quat::sIdentity(),
				JPH::EMotionType::Static, Layers::NonMoving);
			bodySettings.mUserData = entityId;

			const JPH::BodyID id =
				bodyInterface->CreateAndAddBody(bodySettings, JPH::EActivation::DontActivate);
			terrainBodies[entityId] = TerrainBodyEntry{ id, generation, key };
			bodiesAdded = true;
		}

		void destroyTerrainBody(const TerrainBodyEntry& entry) {
			if (entry.id.IsInvalid())
				return;
			bodyInterface->RemoveBody(entry.id);
			bodyInterface->DestroyBody(entry.id);
		}

		void destroyTerrainBodyOf(uint32_t entityId) {
			auto it = terrainBodies.find(entityId);
			if (it == terrainBodies.end())
				return;
			destroyTerrainBody(it->second);
			terrainBodies.erase(it);
		}

		void clearTerrainBodies() {
			for (auto& pair : terrainBodies)
				destroyTerrainBody(pair.second);
			terrainBodies.clear();
		}

		void createBody(uint32_t entityId, const RigidBodyComponent& component,
						const TransformComponent& transform, uint32_t generation) {
			const int bodyType = std::clamp(component.bodyType, 0, 2);
			const JPH::EMotionType motionType = static_cast<JPH::EMotionType>(bodyType);
			const JPH::ObjectLayer layer =
				motionType == JPH::EMotionType::Static ? Layers::NonMoving : Layers::Moving;

			JPH::BodyCreationSettings settings(makeShape(component),
											   toPhysics(transform.position, origin),
											   toPhysics(transform.rotation), motionType, layer);
			settings.mFriction = std::max(component.friction, 0.0f);
			settings.mRestitution = std::max(component.restitution, 0.0f);
			settings.mLinearDamping = std::max(component.linearDamping, 0.0f);
			settings.mAngularDamping = std::max(component.angularDamping, 0.0f);
			settings.mGravityFactor = std::max(component.gravityFactor, 0.0f);

			if (motionType == JPH::EMotionType::Dynamic) {
				settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
				settings.mMassPropertiesOverride.mMass = std::max(component.mass, 0.001f);
			}

			if (component.lockRotation)
				settings.mAllowedDOFs = JPH::EAllowedDOFs::TranslationX
									  | JPH::EAllowedDOFs::TranslationY
									  | JPH::EAllowedDOFs::TranslationZ;

			// Queries report the owning entity; a rigid body and a terrain tile are
			// the only body kinds here, so an id is unambiguous.
			settings.mUserData = entityId;

			const JPH::BodyID id = bodyInterface->CreateAndAddBody(settings, JPH::EActivation::Activate);
			bodies[entityId] = BodyEntry{ id, generation, motionType };
			bodiesAdded = true;
		}

		void destroyBody(const BodyEntry& entry) {
			if (entry.id.IsInvalid())
				return;
			bodyInterface->RemoveBody(entry.id);
			bodyInterface->DestroyBody(entry.id);
		}

		void syncKinematic(EntityRegistry& registry) {
			for (auto& [entityId, entry] : bodies) {
				if (entry.motionType != JPH::EMotionType::Kinematic)
					continue;
				if (!registry.has<TransformComponent>(entityId))
					continue;

				const TransformComponent& transform = registry.get<TransformComponent>(entityId);
				bodyInterface->MoveKinematic(entry.id, toPhysics(transform.position, origin),
											 toPhysics(transform.rotation), kFixedStep);
			}
		}

		void writeBack(EntityRegistry& registry) {
			for (auto& [entityId, entry] : bodies) {
				if (entry.motionType != JPH::EMotionType::Dynamic)
					continue;
				if (!registry.has<TransformComponent>(entityId))
					continue;

				JPH::RVec3 position;
				JPH::Quat rotation;
				bodyInterface->GetPositionAndRotation(entry.id, position, rotation);

				TransformComponent& transform = registry.get<TransformComponent>(entityId);
				transform.position = Vec3(origin.x + static_cast<double>(position.GetX()),
										 origin.y + static_cast<double>(position.GetY()),
										 origin.z + static_cast<double>(position.GetZ()));
				transform.rotation = glm::quat(rotation.GetW(), rotation.GetX(),
											   rotation.GetY(), rotation.GetZ());
			}
		}

		// Closest hit along a ray, shared by the public API and the wheel
		// suspension. Named apart from the VehicleHost override so overload
		// resolution never has to guess.
		bool raycastHit(const Vec3& rayOrigin, const glm::vec3& direction,
						float maxDistance, PhysicsRaycastHit& outHit,
						const JPH::ObjectLayerFilter& objectFilter = JPH::ObjectLayerFilter()) const {
			const float length = glm::length(direction);
			if (length <= 0.0f || maxDistance <= 0.0f)
				return false;

			const JPH::Vec3 unitDirection =
				JPH::Vec3(direction.x, direction.y, direction.z) / length;
			const JPH::RRayCast ray(toPhysics(rayOrigin, origin),
									unitDirection * maxDistance);

			JPH::RayCastResult result;
			if (!physicsSystem.GetNarrowPhaseQuery().CastRay(
					ray, result, JPH::BroadPhaseLayerFilter(), objectFilter))
				return false;

			const JPH::RVec3 hitPoint = ray.GetPointOnRay(result.mFraction);
			outHit.entityId = static_cast<uint32_t>(bodyInterface->GetUserData(result.mBodyID));
			outHit.distance = result.mFraction * maxDistance;
			outHit.point = Vec3(hitPoint.GetX() + origin.x, hitPoint.GetY() + origin.y,
								hitPoint.GetZ() + origin.z);

			JPH::BodyLockRead lock(physicsSystem.GetBodyLockInterface(), result.mBodyID);
			if (lock.Succeeded()) {
				const JPH::Vec3 normal =
					lock.GetBody().GetWorldSpaceSurfaceNormal(result.mSubShapeID2, hitPoint);
				outHit.normal = glm::vec3(normal.GetX(), normal.GetY(), normal.GetZ());
			}

			return true;
		}

		bool raycastGround(const Vec3& rayOrigin, const glm::vec3& direction,
						   float maxDistance, Vec3& outPoint,
						   glm::vec3& outNormal) const override {
			PhysicsRaycastHit hit;
			if (!raycastHit(rayOrigin, direction, maxDistance, hit, IgnoreWheelsFilter()))
				return false;
			outPoint = hit.point;
			outNormal = hit.normal;
			return true;
		}

		// Sphere query for the soft-body solver. ClosestHit keeps the deepest
		// overlap; the reported axis moves the obstacle out of the node, so the
		// node is pushed along its negation.
		bool deepestContact(const Vec3& worldPosition, float radius,
							Vec3& outNormal, float& outDepth,
							uint32_t& outBody) const override {
			const JPH::RVec3 center = toPhysics(worldPosition, origin);

			// One sphere shape and one settings block are reused for every node of
			// every body; rebuilding them per query allocated through Jolt each
			// time. The shape is rebuilt only when the radius actually changes.
			const float clamped = std::max(radius, 0.001f);
			if (!querySphere || queryRadius != clamped) {
				querySphere = new JPH::SphereShape(clamped);
				queryRadius = clamped;
			}

			JPH::ClosestHitCollisionCollector<JPH::CollideShapeCollector> collector;
			physicsSystem.GetNarrowPhaseQuery().CollideShape(
				querySphere, JPH::Vec3::sReplicate(1.0f), JPH::RMat44::sTranslation(center),
				querySettings, center, collector, JPH::BroadPhaseLayerFilter(),
				IgnoreWheelsFilter());

			if (!collector.HadHit() || collector.mHit.mPenetrationDepth <= 0.0f)
				return false;

			const JPH::Vec3 axis = collector.mHit.mPenetrationAxis.Normalized();
			outNormal = Vec3(-axis.GetX(), -axis.GetY(), -axis.GetZ());
			outDepth = collector.mHit.mPenetrationDepth;

			// The body's user data is the owning entity id (see createBody); a
			// terrain tile reports its own entity too, but it is static, so
			// pushBack drops the reaction.
			const JPH::BodyID hitBody = collector.mHit.mBodyID2;
			outBody = hitBody.IsInvalid()
				? UINT32_MAX
				: static_cast<uint32_t>(bodyInterface->GetUserData(hitBody));
			return true;
		}

		// Momentum from a node that was pushed out of this body. Only the
		// application point goes through the origin shift; an impulse is a free
		// vector.
		void pushBack(uint32_t entityId, const Vec3& worldPoint,
					  const Vec3& impulse) const override {
			const BodyEntry* entry = find(entityId);
			if (!entry || entry->motionType != JPH::EMotionType::Dynamic)
				return;

			bodyInterface->ActivateBody(entry->id);
			bodyInterface->AddImpulse(
				entry->id,
				JPH::Vec3(static_cast<float>(impulse.x), static_cast<float>(impulse.y),
						  static_cast<float>(impulse.z)),
				toPhysics(worldPoint, origin));
		}

		uint64_t createWheel(const PhysicsWheelDesc& desc) override {
			const float radius = std::max(desc.radius, 0.02f);
			const float halfWidth = std::max(desc.halfWidth, 0.01f);
			// CylinderShape's axis is its local Y; a wheel's axle is local X.
			JPH::RotatedTranslatedShapeSettings shapeSettings(
				JPH::Vec3::sZero(),
				JPH::Quat::sRotation(JPH::Vec3::sAxisZ(), 0.5f * JPH::JPH_PI),
				new JPH::CylinderShape(halfWidth, radius));
			JPH::ShapeSettings::ShapeResult shape = shapeSettings.Create();
			if (shape.HasError()) {
				VE_CORE_ERROR_PRINT("Physics: wheel shape failed: %s",
									shape.GetError().c_str());
				return 0;
			}

			JPH::BodyCreationSettings settings(shape.Get(), toPhysics(desc.position, origin),
											   toPhysics(desc.rotation),
											   JPH::EMotionType::Dynamic, Layers::Wheel);
			// The slip-angle model owns the tyre force, so the contact must not add
			// friction of its own.
			settings.mFriction = 0.0f;
			settings.mRestitution = 0.0f;
			settings.mLinearDamping = 0.0f;
			settings.mAngularDamping = 0.0f;
			settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
			settings.mMassPropertiesOverride.mMass = std::max(desc.mass, 0.5f);
			settings.mUserData = UINT32_MAX;

			const JPH::BodyID id =
				bodyInterface->CreateAndAddBody(settings, JPH::EActivation::Activate);
			if (id.IsInvalid())
				return 0;
			const uint64_t handle = nextWheelHandle++;
			wheelBodies.emplace(handle, id);
			bodiesAdded = true;
			return handle;
		}

		void destroyWheel(uint64_t handle) override {
			auto it = wheelBodies.find(handle);
			if (it == wheelBodies.end())
				return;
			if (!it->second.IsInvalid()) {
				bodyInterface->RemoveBody(it->second);
				bodyInterface->DestroyBody(it->second);
			}
			wheelBodies.erase(it);
		}

		bool wheelPose(uint64_t handle, Vec3& outPosition,
					   glm::quat& outRotation) const override {
			const JPH::BodyID* id = findWheel(handle);
			if (!id)
				return false;

			JPH::RVec3 position;
			JPH::Quat rotation;
			bodyInterface->GetPositionAndRotation(*id, position, rotation);
			outPosition = Vec3(origin.x + static_cast<double>(position.GetX()),
							   origin.y + static_cast<double>(position.GetY()),
							   origin.z + static_cast<double>(position.GetZ()));
			outRotation = glm::quat(rotation.GetW(), rotation.GetX(),
									rotation.GetY(), rotation.GetZ());
			return true;
		}

		glm::vec3 wheelLinearVelocity(uint64_t handle) const override {
			const JPH::BodyID* id = findWheel(handle);
			if (!id)
				return glm::vec3(0.0f);
			const JPH::Vec3 velocity = bodyInterface->GetLinearVelocity(*id);
			return glm::vec3(velocity.GetX(), velocity.GetY(), velocity.GetZ());
		}

		void wheelAddForce(uint64_t handle, const glm::vec3& force) override {
			const JPH::BodyID* id = findWheel(handle);
			if (!id)
				return;
			bodyInterface->AddForce(*id, JPH::Vec3(force.x, force.y, force.z));
		}

		void wheelAddImpulse(uint64_t handle, const glm::vec3& impulse) override {
			const JPH::BodyID* id = findWheel(handle);
			if (!id)
				return;
			bodyInterface->AddImpulse(*id, JPH::Vec3(impulse.x, impulse.y, impulse.z));
		}

		void wheelSetRotation(uint64_t handle, const glm::quat& rotation) override {
			const JPH::BodyID* id = findWheel(handle);
			if (!id)
				return;
			bodyInterface->SetRotation(*id, toPhysics(rotation), JPH::EActivation::Activate);
		}

		void wheelSetAngularVelocity(uint64_t handle, const glm::vec3& omega) override {
			const JPH::BodyID* id = findWheel(handle);
			if (!id)
				return;
			bodyInterface->SetAngularVelocity(*id, JPH::Vec3(omega.x, omega.y, omega.z));
		}

		void wheelSetFriction(uint64_t handle, float friction) override {
			const JPH::BodyID* id = findWheel(handle);
			if (!id)
				return;
			bodyInterface->SetFriction(*id, std::max(friction, 0.0f));
			// Contacts this body already cached keep their old coefficient until
			// they are rebuilt; without this the released wheel slides frictionless
			// for as long as it stays in contact.
			bodyInterface->InvalidateContactCache(*id);
			// The strut used to activate it every step; once that stops, it has to
			// start falling and rolling on the very step it comes free.
			bodyInterface->ActivateBody(*id);
		}

		JPH::ObjectVsBroadPhaseLayerFilterTable objectVsBroadPhaseLayerFilter;
		JPH::PhysicsSystem physicsSystem;
		JPH::TempAllocatorImpl tempAllocator{ 16 * 1024 * 1024 };
		JPH::JobSystemThreadPool jobSystem{ 2048, 8, 2 };
		JPH::BodyInterface* bodyInterface = nullptr;

		Vec3 origin{ 0.0 };
		std::unordered_map<uint32_t, BodyEntry> bodies;
		std::unordered_map<uint32_t, TerrainBodyEntry> terrainBodies;
		// Wheel bodies have no owning entity: VehicleSystem creates and destroys
		// them through opaque handles. The whole map dies with the Jolt world.
		std::unordered_map<uint64_t, JPH::BodyID> wheelBodies;
		uint64_t nextWheelHandle = 1;
		SoftBodySystem softBodies;
		VehicleSystem vehicles;
		// Reused by deepestContact; see the comment there. Mutable so the const
		// query can lazily create the shape.
		mutable JPH::RefConst<JPH::SphereShape> querySphere;
		mutable float queryRadius = 0.0f;
		JPH::CollideShapeSettings querySettings;
		float accumulator = 0.0f;
		bool bodiesAdded = false;
	};

	PhysicsWorld::PhysicsWorld(const Vec3& inOrigin)
		: m_impl(CreateScope<Impl>(inOrigin)) {
	}

	PhysicsWorld::~PhysicsWorld() = default;

	void PhysicsWorld::step(EntityRegistry& registry, float deltaTime) {
		m_impl->step(registry, deltaTime);
	}

	void PhysicsWorld::syncBodies(EntityRegistry& registry) {
		m_impl->syncBodies(registry);
	}

	void PhysicsWorld::setGravity(const glm::vec3& gravity) {
		m_impl->physicsSystem.SetGravity(JPH::Vec3(gravity.x, gravity.y, gravity.z));
	}

	void PhysicsWorld::applyImpulse(uint32_t entityId, const glm::vec3& impulse) {
		Impl::BodyEntry* entry = m_impl->find(entityId);
		if (!entry || entry->motionType != JPH::EMotionType::Dynamic)
			return;

		m_impl->bodyInterface->ActivateBody(entry->id);
		m_impl->bodyInterface->AddImpulse(entry->id, JPH::Vec3(impulse.x, impulse.y, impulse.z));
	}

	void PhysicsWorld::setLinearVelocity(uint32_t entityId, const glm::vec3& velocity) {
		Impl::BodyEntry* entry = m_impl->find(entityId);
		if (!entry || entry->motionType != JPH::EMotionType::Dynamic)
			return;

		m_impl->bodyInterface->SetLinearVelocity(entry->id, JPH::Vec3(velocity.x, velocity.y, velocity.z));
		m_impl->bodyInterface->ActivateBody(entry->id);
	}

	glm::vec3 PhysicsWorld::getLinearVelocity(uint32_t entityId) const {
		const Impl::BodyEntry* entry = m_impl->find(entityId);
		if (!entry)
			return glm::vec3(0.0f);

		const JPH::Vec3 velocity = m_impl->bodyInterface->GetLinearVelocity(entry->id);
		return glm::vec3(velocity.GetX(), velocity.GetY(), velocity.GetZ());
	}

	void PhysicsWorld::teleport(uint32_t entityId, const Vec3& position, const glm::quat& rotation) {
		Impl::BodyEntry* entry = m_impl->find(entityId);
		if (!entry)
			return;

		m_impl->bodyInterface->SetPositionAndRotation(
			entry->id, Impl::toPhysics(position, m_impl->origin),
			Impl::toPhysics(rotation), JPH::EActivation::Activate);
	}

	bool PhysicsWorld::raycast(const Vec3& rayOrigin, const glm::vec3& direction,
							   float maxDistance, PhysicsRaycastHit& outHit) const {
		return m_impl->raycastHit(rayOrigin, direction, maxDistance, outHit);
	}

	bool PhysicsWorld::hasBody(uint32_t entityId) const {
		return m_impl->bodies.find(entityId) != m_impl->bodies.end();
	}

}
