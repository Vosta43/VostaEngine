#include "vepch.h"
#include "SceneView.h"

#include "MouseButtonCodes.h"
#include "Core/Application.h"
#include "Core/Window.h"
#include "Core/Events/Event.h"
#include "Core/Events/EventDispatcher.h"
#include "Core/Events/MouseButtonPressedEvent.h"
#include "Core/Events/MouseButtonReleasedEvent.h"
#include "Core/Events/MouseScrolledEvent.h"
#include "Renderer/FrameBuffer.h"
#include "Renderer/RenderCommand.h"
#include "Renderer/RenderPipeline.h"
#include "Renderer/Renderer2D.h"
#include "Renderer/Renderer3D.h"
#include "Renderer/SceneViewRenderer.h"
#include "Renderer/Shader.h"
#include "Scene/Scene.h"
#include "Scene/Components.h"

namespace ve {

    namespace {

        // The renderer subsystems are process-global, so every view shares one init.
        void initRendererGlobalsOnce() {
            static bool initialized = false;
            if (initialized) return;
            initialized = true;

            RenderCommand::init();
            RenderCommand::setDepthTesting(true);
            if (auto* window = Application::get().getWindow())
                window->setCursorMode(CursorMode::Normal);
            Renderer2D::init();
            Renderer3D::init();
        }

        // Chase rig: rebuild the camera pose from a named entity's live pose. The
        // camera entity's own position is ignored (its rotation stays a local
        // mount angle). An unmatched name falls back to the authored pose.
        glm::mat4 followPose(Scene& scene, const CameraComponent& cam,
                             const TransformComponent& cameraTf) {
            EntityRegistry& registry = scene.getRegistry();
            for (uint32_t id : registry.group<NameComponent, TransformComponent>()) {
                if (registry.get<NameComponent>(id).name != cam.followTarget)
                    continue;

                const TransformComponent& targetTf = registry.get<TransformComponent>(id);
                glm::quat rotation = targetTf.rotation;

                // Yaw-only rig: take the target's heading, drop pitch/roll and keep
                // the horizon level, so a tumbling or airborne body never flips the
                // view. A nearly vertical heading has no usable yaw, so the target's
                // full orientation stands.
                if (cam.followYawOnly) {
                    const glm::vec3 heading =
                        targetTf.rotation * glm::vec3(0.0f, 0.0f, -1.0f);
                    const glm::vec3 flat(heading.x, 0.0f, heading.z);
                    const float flatLength = glm::length(flat);
                    if (flatLength > 1e-4f) {
                        const glm::vec3 forward = flat / flatLength;
                        const glm::vec3 up(0.0f, 1.0f, 0.0f);
                        // Column basis: X = right, Y = world up, Z = -forward.
                        rotation = glm::quat_cast(
                            glm::mat3(glm::cross(forward, up), up, -forward));
                    }
                }

                glm::mat4 world = glm::mat4_cast(rotation * cameraTf.rotation);
                world[3] = glm::vec4(
                    glm::vec3(targetTf.position) + rotation * cam.followOffset, 1.0f);
                return world;
            }
            return cameraTf.matrix();
        }

    }

    SceneView::SceneView(const Ref<Scene>& scene, const SceneViewConfig& config)
        : m_scene(scene)
        , m_viewRenderer(scene ? CreateRef<SceneViewRenderer>(scene) : nullptr)
        , m_cameraController(config.orthoLeft, config.orthoRight, config.orthoBottom, config.orthoTop)
        , m_sceneCamera(config.orthoLeft, config.orthoRight, config.orthoBottom, config.orthoTop)
        , m_config(config)
        , m_width(config.width)
        , m_height(config.height)
    {
        // Deterministic start: the fly-cam is active only while the host drives it
        // (right-drag in both hosts), never from an uninitialized m_active read.
        m_cameraController.setActive(false);
    }

    SceneView::~SceneView() {
        if (!m_dispatcher)
            return;
        for (uint64_t id : m_subscriptionIds)
            m_dispatcher->unsubscribe(id);
    }

    void SceneView::onAttach() {
        if (m_attached) return;
        m_attached = true;

        initRendererGlobalsOnce();

        auto& shaderLib = Application::get().getShaderLibrary();
        for (const std::string& path : m_config.sceneShaders)
            shaderLib.load(path);

        if (!m_config.pipelinePath.empty()) {
            m_pipeline = CreateRef<RenderPipeline>();
            m_pipeline->init(m_width, m_height, m_config.pipelinePath);
        }

        m_cameraController.getCamera().setProjectionType(m_config.perspective);
        // The scene camera is re-configured from the component each frame it drives;
        // this keeps it perspective for the frames before that happens.
        m_sceneCamera.setProjectionType(m_config.perspective);

        auto* dispatcher = Application::get().getDispatcher();
        m_dispatcher = dispatcher;
        m_subscriptionIds[0] = dispatcher->subscribe(Event::Type::MouseScrolled,
            [this](Event& e) { handleScroll(e); });
        m_subscriptionIds[1] = dispatcher->subscribe(Event::Type::MouseButtonPressed,
            [this](Event& e) { handleMousePressed(e); });
        m_subscriptionIds[2] = dispatcher->subscribe(Event::Type::MouseButtonReleased,
            [this](Event& e) { handleMouseReleased(e); });
    }

    void SceneView::setInputEnabled(bool enabled) {
        m_inputEnabled = enabled;
    }

    void SceneView::setSize(uint32_t width, uint32_t height) {
        if (width == 0 || height == 0) return;
        if (m_framebuffer && m_framebuffer->getWidth() == width && m_framebuffer->getHeight() == height)
            return;

        m_width  = width;
        m_height = height;
        m_framebuffer = Framebuffer::create(width, height);
    }

    void SceneView::onUpdate(float deltaTime) {
        if (!m_framebuffer) return;

        const bool sceneDriven = isSceneDriven();
        Camera& camera = sceneDriven ? m_sceneCamera : m_cameraController.getCamera();

        if (sceneDriven) {
            // The free camera is suspended while a scene camera is piloted;
            // release it so returning to Editor mode does not resume a stale drag.
            m_cameraController.setActive(false);
            applySceneCamera(m_sceneCamera);
        } else {
            m_cameraController.onUpdate(deltaTime);
        }

        camera.setAspectRatio(static_cast<float>(m_width) / static_cast<float>(m_height));
        camera.setViewportSize(m_width, m_height);

        if (m_pipeline && m_viewRenderer)
            m_viewRenderer->render(camera, m_pipeline, m_framebuffer);
    }

    bool SceneView::isSceneDriven() const {
        if (m_cameraSource != CameraSource::Scene)
            return false;
        Entity entity;
        return resolveSceneCameraEntity(entity);
    }

    bool SceneView::resolveSceneCameraEntity(Entity& out) const {
        if (!m_scene) return false;

        // The piloted entity, or the scene's primary when none was chosen. A
        // stale id (entity deleted since it was picked, or its slot reused by a
        // non-camera) is treated as no pick at all and falls back to primary --
        // otherwise the viewport silently drops to the free camera while the
        // toolbar still reports a scene camera.
        auto& registry = m_scene->getRegistry();
        Entity entity = m_sceneCameraEntity;
        if (entity.getId() == 0xFFFFFFFFu
            || !registry.has<CameraComponent>(entity)
            || !registry.has<TransformComponent>(entity))
            entity = m_scene->getPrimaryCameraEntity();
        if (entity.getId() == 0xFFFFFFFFu) return false;

        if (!registry.has<CameraComponent>(entity) || !registry.has<TransformComponent>(entity))
            return false;

        out = entity;
        return true;
    }

    void SceneView::applySceneCamera(Camera& camera) {
        Entity entity;
        if (!resolveSceneCameraEntity(entity)) return;

        const CameraComponent& cam = m_scene->getComponent<CameraComponent>(entity);
        const TransformComponent& tf = m_scene->getComponent<TransformComponent>(entity);

        camera.setWorldTransform(cam.followTarget.empty()
            ? tf.matrix() : followPose(*m_scene, cam, tf));
        camera.setProjectionType(cam.perspective);
        camera.setPerspectiveFov(cam.fov);
        camera.setNearPlane(cam.nearPlane);
        camera.setFarPlane(cam.farPlane);
    }

    SceneViewRenderer& SceneView::getViewRenderer() {
        return *m_viewRenderer;
    }

    void SceneView::setScene(const Ref<Scene>& scene) {
        m_scene = scene;
        m_viewRenderer = scene ? CreateRef<SceneViewRenderer>(scene) : nullptr;
    }

    uint32_t SceneView::getColorAttachmentId() const {
        return m_framebuffer ? m_framebuffer->getColorAttachmentRendererID() : 0;
    }

    void SceneView::setWireframe(bool wireframe) {
        if (m_viewRenderer) m_viewRenderer->setWireframe(wireframe);
    }

    void SceneView::setLodDebug(int mode) {
        if (m_viewRenderer) m_viewRenderer->setLodDebug(mode);
    }

    void SceneView::setGroundGrid(bool groundGrid) {
        if (m_viewRenderer) m_viewRenderer->setGroundGrid(groundGrid);
    }

    void SceneView::setTAAEnabled(bool enabled) {
        if (m_viewRenderer) m_viewRenderer->setTAAEnabled(enabled);
    }

    void SceneView::setRVTDebugView(int view) {
        if (m_viewRenderer) m_viewRenderer->setRVTDebugView(view);
    }

    void SceneView::setShowGlobe(bool show) {
        if (m_viewRenderer) m_viewRenderer->setShowGlobe(show);
    }

    void SceneView::setFrustumCulling(bool enabled) {
        if (m_viewRenderer) m_viewRenderer->setFrustumCulling(enabled);
    }

    GlobeStats SceneView::getGlobeStats() const {
        return m_viewRenderer ? m_viewRenderer->getGlobeStats() : GlobeStats{};
    }

    MeshLodStats SceneView::getMeshLodStats() const {
        return m_viewRenderer ? m_viewRenderer->getMeshLodStats() : MeshLodStats{};
    }

    MeshCullStats SceneView::getMeshCullStats() const {
        return m_viewRenderer ? m_viewRenderer->getMeshCullStats() : MeshCullStats{};
    }

    void SceneView::handleScroll(Event& e) {
        if (!m_inputEnabled || isSceneDriven()) return;
        m_cameraController.onEvent(e);
    }

    void SceneView::handleMousePressed(Event& e) {
        auto& me = static_cast<MouseButtonPressedEvent&>(e);
        if (me.getButton() == VE_MOUSE_BUTTON_RIGHT && m_inputEnabled && !isSceneDriven()) {
            m_cameraController.setActive(true);
            if (auto* window = Application::get().getWindow())
                window->setCursorMode(CursorMode::Disabled);
        }
    }

    void SceneView::handleMouseReleased(Event& e) {
        auto& me = static_cast<MouseButtonReleasedEvent&>(e);
        // Released unconditionally: losing the view mid-drag must not strand the
        // cursor hidden or the controller stuck active.
        if (me.getButton() == VE_MOUSE_BUTTON_RIGHT) {
            m_cameraController.setActive(false);
            if (auto* window = Application::get().getWindow())
                window->setCursorMode(CursorMode::Normal);
        }
    }

}
