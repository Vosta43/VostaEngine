#pragma once
#include "Core/Log.h"
#include "Core/Types.h"
#include "Renderer/Projection.h"
#include <glm.hpp>
#include <gtc/matrix_transform.hpp>
#include <gtc/quaternion.hpp>

namespace ve {

    class VE_API Camera {
    public:
        Camera(float left, float right, float bottom, float top)
            : m_projectionMatrix(makeOrtho(left, right, bottom, top, -1.0f, 100.0f))
            , m_viewMatrix(1.0f)
            , m_position(0.0f)
            , m_rotation(0.0f)
            , m_perspectiveFov(45.0f)
            , m_left(left), m_right(right), m_bottom(bottom), m_top(top) {

            // The ortho members must be valid before recalculateProjection() reads
            // them: the ctor makes an ortho matrix, so the call below takes that
            // branch (m_isPerspective is still false here).
            recalculateProjection();
        }
        void setAspectRatio(float aspectRatio) {
            m_aspectRatio = aspectRatio;
            recalculateProjection();
        }
        
        void setFarPlane(float fp) {
            m_farPlane = fp;
            recalculateProjection();
        }

        float getFarPlane() {
            return m_farPlane;
        }

        void recalculateProjection() {
            //VE_CORE_SUCCESS_PRINT("FOV=%.2f Aspect=%.2f", m_perspectiveFov, m_aspectRatio);
            if (m_isPerspective) {
                m_projectionMatrix = makePerspective(glm::radians(m_perspectiveFov), m_aspectRatio, m_nearPlane, m_farPlane);
            }
            else {
                float halfHeight = (m_top - m_bottom) * 0.5f;
                float halfWidth = halfHeight * m_aspectRatio;
                m_projectionMatrix = makeOrtho(-halfWidth, halfWidth, -halfHeight, halfHeight, -1.0f, 100.0f);
            }
        }

        void setPosition(const ve::Vec3& position) {
            m_position = position;
            recalculateViewMatrix();
        }

        const ve::Vec3& getPosition() const { return m_position; }

        // Pose straight from a world matrix (an entity's Transform): the view is
        // its inverse, the position its translation. The yaw/pitch/roll fields are
        // left alone -- they only drive the input-driven fly-cam.
        void setWorldTransform(const glm::mat4& world) {
            m_position = ve::Vec3(glm::vec3(world[3]));
            m_viewMatrix = glm::inverse(world);
        }

        void setNearPlane(float np) {
            m_nearPlane = np;
            recalculateProjection();
        }

        float getYaw() const { return m_yaw; }
        float getPitch() const { return m_pitch; }

        void setRotation(float rotation) {
            m_rotation = rotation;
            recalculateViewMatrix();
        }

        void setProjectionType(bool perspective) {
            m_isPerspective = perspective;
            recalculateProjection();
        }

        // Is for jitter calculation.
        void setViewportSize(uint32_t w, uint32_t h) {
            m_viewportWidth = w;
            m_viewportHeight = h;
        }

        const glm::mat4& getPrevViewProjectionMatrix() const {
            return m_prevViewProjectionMatrix;
        }

        // The same counter that drives the halton projection jitter: frame N
        // here is the same temporal sample the cloud blue-noise phase is meant
        // to match, so both TAA stacks share one time base.
        uint32_t getFrameIndex() const { return m_frameIndex; }

        glm::mat4 getJitteredProjectionMatrix() const;
        // Store prevVP and frameIndex++
        void endFrame();

        void setJitterEnabled(bool b) { m_jitterEnabled = b; }

        const glm::mat4& getProjectionMatrix() const { return m_projectionMatrix; }
        const glm::mat4& getViewMatrix() const { return m_viewMatrix; }
        glm::mat4 getViewProjectionMatrix() const { return m_projectionMatrix * m_viewMatrix; }

        // View matrix for the render boundary. Render space is anchored at the
        // camera, so the eye sits at its origin and this is the bare orientation:
        // there is no translation to rebase and none to lose precision on. The
        // absolute view (getViewMatrix) keeps the chart translation for scene
        // queries; only this one reaches the GPU.
        glm::mat4 getRenderViewMatrix() const {
            return glm::mat4(glm::mat3(m_viewMatrix));
        }

        void setYawPitch(float yaw, float pitch) {
            m_yaw = yaw;
            // Same clamp as rotate(): at exactly +/-90 the front vector is
            // vertical, cross(front, up) is zero and getRight() yields NaN. A
            // restored sidecar could carry that angle.
            m_pitch = glm::clamp(pitch, -89.0f, 89.0f);
            recalculateViewMatrix();
        }

        void rotate(float deltaYaw, float deltaPitch) {
            m_yaw -= deltaYaw; 
            m_pitch += deltaPitch;

            if (m_pitch > 89.0f) m_pitch = 89.0f;
            if (m_pitch < -89.0f) m_pitch = -89.0f;

            recalculateViewMatrix();
        }

        bool isPerspective() const {return m_isPerspective;}

        float getPerspectiveFov() const {return m_perspectiveFov;}

        void setPerspectiveFov(float fov) {
            m_perspectiveFov = fov;
            recalculateProjection();
        }

        void setOrthoBounds(float left, float right, float bottom, float top) {
            m_left = left; m_right = right; m_bottom = bottom; m_top = top;
            recalculateProjection();
        }

        void addRoll(float deltaRoll) {
            m_roll += deltaRoll;
            recalculateViewMatrix();
        }

        glm::vec3 getFront() const {
            glm::quat pitchQuat = glm::angleAxis(glm::radians(m_pitch), glm::vec3(1.0f, 0.0f, 0.0f));
            glm::quat yawQuat = glm::angleAxis(glm::radians(m_yaw), glm::vec3(0.0f, 1.0f, 0.0f));
            glm::quat rollQuat = glm::angleAxis(glm::radians(m_roll), glm::vec3(0.0f, 0.0f, 1.0f));
            glm::quat orientation = yawQuat * pitchQuat * rollQuat;
            return glm::normalize(orientation * glm::vec3(0.0f, 0.0f, -1.0f));
        }

        glm::vec3 getRight() const {
            return glm::normalize(glm::cross(getFront(), glm::vec3(0.0f, 1.0f, 0.0f)));
        }
        

    private:
        void recalculateViewMatrix() {
            glm::quat pitchQuat = glm::angleAxis(glm::radians(m_pitch), glm::vec3(1.0f, 0.0f, 0.0f));
            glm::quat yawQuat = glm::angleAxis(glm::radians(m_yaw), glm::vec3(0.0f, 1.0f, 0.0f));
            glm::quat rollQuat = glm::angleAxis(glm::radians(m_roll), glm::vec3(0.0f, 0.0f, 1.0f));
            glm::quat orientation = yawQuat * pitchQuat * rollQuat;

            // View = [R^T | -R^T * position], rotation straight from the orientation
            // quaternion. The obvious lookAt(position, position + front, up) recovers
            // the direction by subtracting two positions, which rounds it to the
            // position's float32 ULP: 4.9e-4 rad at 7 km (0.6 px at 1000 px / 45 deg),
            // 0.5 rad at planetary radius. That snaps the whole frame every time the
            // camera turns. The translation below is still inherently float32 -- that
            // is the large-world-coordinate problem, solved by camera-relative
            // rendering, not here.
            glm::mat3 rotT = glm::mat3_cast(glm::conjugate(orientation));
            m_viewMatrix = glm::mat4(rotT);
            // The absolute view. The translation is float32 by nature -- fine for
            // scene queries, which work in world space anyway; the render path uses
            // getRenderViewMatrix instead.
            m_viewMatrix[3] = glm::vec4(-(rotT * glm::vec3(m_position)), 1.0f);
        }
    private:

        glm::mat4 m_projectionMatrix;
        glm::mat4 m_viewMatrix;

        ve::Vec3 m_position;
        float m_rotation;
        float m_yaw = -90.0f;
        float m_pitch = 0.0f;
        float m_roll = 0.0f;
        float m_aspectRatio = 1.0f;
        float m_perspectiveFov;

        float m_nearPlane = 0.1f;
        float m_farPlane = 1200.0f;

        float m_left, m_right, m_bottom, m_top;
        bool m_isPerspective = false;

        glm::mat4 m_prevViewProjectionMatrix = glm::mat4(1.0f);
        uint32_t m_frameIndex = 0;
        bool m_jitterEnabled = true;
        uint32_t m_viewportWidth = 1,m_viewportHeight = 1;
    };

}