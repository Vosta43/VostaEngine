#include "vepch.h"
#include "Scene.h"
#include "Components.h"
#include "Physics/PhysicsWorld.h"

#include "Renderer/Renderer2D.h"
#include "Renderer/Renderer3D.h"
#include "Renderer/RenderCommand.h"
#include "Renderer/Texture.h"
#include "Core/Application.h"
#include "Audio/AudioDevice.h"
#include "Renderer/CameraController.h"
#include <glm.hpp>
#include <gtc/matrix_transform.hpp>


namespace ve {

	namespace {
		// Simulation advances in fixed slices; rendering and audio stay per frame.
		constexpr double kFixedStep = 1.0 / 60.0;
		constexpr int kMaxFixedStepsPerFrame = 4;
	}

	Scene::Scene(){
	
		


		
	}
	Scene::~Scene() {}

	void Scene::onComponentAssigned(std::type_index type, Entity entity) {
		if (const ComponentTypeInfo* info = findComponentType(type))
			if (info->initialize)
				info->initialize(m_entityRegistry, entity);
	}

	void Scene::onUpdate(float deltaTime){

		if (deltaTime > 0.0f)
			m_fixedAccumulator += static_cast<double>(deltaTime);

		int steps = 0;
		while (m_fixedAccumulator >= kFixedStep && steps < kMaxFixedStepsPerFrame) {
			tickFixedStep(static_cast<float>(kFixedStep));
			m_fixedAccumulator -= kFixedStep;
			++steps;
		}

		// A long hitch would otherwise queue more work than later frames can
		// retire, turning one stall into a permanent slowdown (spiral of death).
		if (steps == kMaxFixedStepsPerFrame && m_fixedAccumulator >= kFixedStep)
			m_fixedAccumulator = 0.0;

		// Once per frame, after the fixed slices that produced this frame's state.
		tickFrameSystems(deltaTime);

		if (m_audioEnabled) {
			updateAudioListener();
			tickAudio();
		}
	}

	void Scene::tickFixedStep(float fixedDt) {
		m_ecsystemGraph.onUpdate(fixedDt);
		tickPhysics(fixedDt);
		tickParticles(fixedDt);
	}

	void Scene::tickFrameSystems(float deltaTime) {
		// Copied: a system may add or remove frame systems from its own tick.
		const std::vector<Ref<ECSystemBase>> systems = m_frameSystems;
		for (const Ref<ECSystemBase>& system : systems) {
			if (std::find(m_frameSystems.begin(), m_frameSystems.end(), system) != m_frameSystems.end())
				system->onUpdate(deltaTime);
		}
	}

	void Scene::stepFixed() {
		tickFixedStep(static_cast<float>(kFixedStep));
		// Paused single-stepping has to advance the module too: its tick is what
		// gameplay is, and a paused host still renders what it produces.
		tickFrameSystems(static_cast<float>(kFixedStep));
	}

	void Scene::ensurePhysicsWorld() {
		if (m_physicsWorld)
			return;
		// Terrain tiles collide without a rigid body, and gameplay raycasts them,
		// so they need a world too. A soft body also queries colliders while
		// having no rigid body of its own.
		if (m_entityRegistry.view<RigidBodyComponent>().empty() &&
			m_entityRegistry.view<TerrainComponent>().empty() &&
			m_entityRegistry.view<SoftBodyComponent>().empty())
			return;

		// Simulate around the play area, where float precision is still meaningful.
		Vec3 origin(0.0);
		const Entity camera = getPrimaryCameraEntity();
		if (camera.getId() != 0xFFFFFFFFu && m_entityRegistry.has<TransformComponent>(camera))
			origin = m_entityRegistry.get<TransformComponent>(camera).position;

		m_physicsWorld = CreateScope<PhysicsWorld>(origin);
		m_physicsWorld->syncBodies(m_entityRegistry);
	}

	PhysicsWorld* Scene::getPhysics() {
		ensurePhysicsWorld();
		return m_physicsWorld.get();
	}

	void Scene::tickPhysics(float deltaTime) {
		ensurePhysicsWorld();
		if (m_physicsWorld)
			m_physicsWorld->step(m_entityRegistry, deltaTime);
	}

	void Scene::tickParticles(float deltaTime) {
		for (uint32_t entityId : m_entityRegistry.view<ParticleComponent>())
			m_entityRegistry.get<ParticleComponent>(entityId).tick(deltaTime);
	}

	void Scene::updateAudioListener() {
		Entity camera = getPrimaryCameraEntity();
		if (camera.getId() == 0xFFFFFFFFu || !m_entityRegistry.has<TransformComponent>(camera))
			return;

		const TransformComponent& transform = m_entityRegistry.get<TransformComponent>(camera);
		AudioDevice& device = AudioDevice::get();
		device.setListenerPosition(transform.position);
		device.setListenerOrientation(
			transform.rotation * glm::vec3(0.0f, 0.0f, -1.0f),
			transform.rotation * glm::vec3(0.0f, 1.0f, 0.0f));
	}

	void Scene::tickAudio() {
		for (uint32_t entityId : m_entityRegistry.group<AudioSourceComponent, TransformComponent>()) {
			m_entityRegistry.get<AudioSourceComponent>(entityId).tick(
				m_entityRegistry.get<TransformComponent>(entityId).position);
		}
	}

	void Scene::stopAudio() {
		for (uint32_t entityId : m_entityRegistry.view<AudioSourceComponent>())
			m_entityRegistry.get<AudioSourceComponent>(entityId).stop();
	}

	//void Scene::onUpdate(float deltaTime) {
	//	auto group = m_entityRegistry.group<TransformComponent,SpriteRendererComponent>();
	//	for (auto& et : group) {
	//		auto& transform = m_entityRegistry.get<TransformComponent>(et);
	//		auto& sprite = m_entityRegistry.get<SpriteRendererComponent>(et);

	//		transform.transform = glm::rotate(transform.transform, deltaTime * 1.0f, glm::vec3(0, 1, 0));

	//		Renderer2D::drawQuad(transform.transform, sprite.size, sprite.textureHandle, glm::vec4(1.0f));
	//	}
	//
	//	auto meshGroup = m_entityRegistry.group<TransformComponent, StaticMeshComponent>();
	//	for (auto& et : meshGroup) {
	//		auto& transform = m_entityRegistry.get<TransformComponent>(et);
	//		auto& meshComp = m_entityRegistry.get<StaticMeshComponent>(et);
	//		Renderer3D::drawMesh(transform.transform, meshComp.staticMeshHandle);
	//	}

	//	auto terrainGroup = m_entityRegistry.group<TransformComponent, TerrainComponent>();
	//	for (auto& et : terrainGroup) {
	//		auto& transform = m_entityRegistry.get<TransformComponent>(et);
	//		auto& terrainComp = m_entityRegistry.get<TerrainComponent>(et);
	//		if (terrainComp.generatedMeshHandle.isValid()) {
	//			Renderer3D::drawMesh(transform.transform, terrainComp.generatedMeshHandle);
	//		}
	//	}

	//	auto skyView = m_entityRegistry.view<SkyBoxComponent>();
	//	if (!skyView.empty()) {
	//		auto entity = *skyView.begin();
	//		auto& skyComp = m_entityRegistry.get<SkyBoxComponent>(entity);

	//		Ref<TextureCubeMap> cubemap = ResourceManager::get<TextureCubeMap>(skyComp.textureCubeMapHandle);
	//		if (cubemap) {
	//			// Retrieve current camera matrices
	//			Renderer3D::setSkyboxTexture(cubemap);
	//			Renderer3D::drawSkybox(m_viewMatrix, m_projMatrix);
	//		}
	//	}


	//}

	void Scene::setCameraMatrices(const glm::mat4& view, const glm::mat4& proj) {
		m_viewMatrix = view;
		m_projMatrix = proj;
	}

	void Scene::setCameraPosition(const ve::Vec3& pos)
	{
		m_cameraPosition = pos;
	}

	
	void Scene::onPickingRender() {

		auto view = m_entityRegistry.group<TransformComponent, SpriteRendererComponent>();
		for (auto entity : view) {
			auto& transform = m_entityRegistry.get<TransformComponent>(entity);
			auto& sprite = m_entityRegistry.get<SpriteRendererComponent>(entity);

			glm::mat4 tf = transform.matrix();
			glm::vec2 size = sprite.size;
			uint32_t entityID = (uint32_t)entity; 

			Renderer2D::drawPickingQuad(tf, size, entityID);
		}
		
		auto meshGroup = m_entityRegistry.group<TransformComponent, StaticMeshComponent>();
		for (auto& et : meshGroup) {
			auto& transform = m_entityRegistry.get<TransformComponent>(et);
			auto& meshComp = m_entityRegistry.get<StaticMeshComponent>(et);
			uint32_t entityID = (uint32_t)et;
			Renderer3D::drawPickingMesh(transform.matrix(), meshComp.staticMeshHandle, entityID);
		}

		auto terrainGroup = m_entityRegistry.group<TransformComponent, TerrainComponent>();
		for (auto& et : terrainGroup) {
			auto& transform = m_entityRegistry.get<TransformComponent>(et);
			auto& terrainComp = m_entityRegistry.get<TerrainComponent>(et);
			if (terrainComp.mesh) {
				uint32_t entityID = (uint32_t)et;
				Renderer3D::drawPickingMesh(transform.matrix(), terrainComp.mesh, entityID);
			}
		}

	}

	Entity Scene::createEntity() {
		return m_entityRegistry.create();
	}

	Entity Scene::getPrimaryCameraEntity() {
		Entity fallback;   // invalid by default
		for (uint32_t id : m_entityRegistry.view<CameraComponent>()) {
			if (m_entityRegistry.get<CameraComponent>(id).primary)
				return m_entityRegistry.getEntity(id);
			if (fallback.getId() == 0xFFFFFFFFu)
				fallback = m_entityRegistry.getEntity(id);
		}
		return fallback;
	}
}