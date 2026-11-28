#pragma once
#include <VostaEngine.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

#include "EditorCameraStore.h"
#include "EditorViewController.h"
#include "PieSession.h"
#include "SceneDocument.h"

#include "Panels/AiPanel.h"
#include "Panels/AssetEditorHost.h"
#include "Panels/AssetManagerPanel.h"
#include "Panels/EditorDialogs.h"
#include "Panels/FileBrowser.h"
#include "Panels/JsonEditorPanel.h"
#include "Panels/TerrainMapPanel.h"
#include "SubEditors/TerrainEditor.h"
#include "Viewport/ViewportOverlays.h"
#include "Viewport/ViewportToolbar.h"

#include <glm.hpp>

namespace ve {

    // The editor's orchestrator: it owns the dockspace, the viewport window and
    // the shared state (selection, viewport cursor, brush flags, play session)
    // that the editor's modules read and write by reference, and it decides the
    // ORDER of operations that cross modules -- the camera sidecar around a scene
    // switch, terrain data before scene serialization, the play-session guards.
    // The work itself lives in the modules it hosts.
    class EditorLayer : public Layer {
    public:
        EditorLayer();

        void onAttach() override;
        void onDetach() override;
        void onUIRender() override;
        void onUpdate() override;

        // Save the open scene under the current save name. Returns false when
        // nothing was written (no file name yet, or the write failed).
        bool saveScene();
        // Load the .veworld named `name` from the project's scenes folder.
        void loadScene(const std::string& name);

        // Current document, for the editor-side adapter (EditorMcpTools) to bind
        // its scene provider and report the saved path. Ordinary accessors -- no
        // protocol vocabulary.
        Ref<Scene> currentScene();
        const std::filesystem::path& currentScenePath() const;

        // Double-click entry point from the file browser: dispatches on the
        // file's kind (a .veworld loads as a scene, a plain .json opens the JSON
        // editor, anything else is an asset the AssetEditorHost opens).
        void openFile(const std::string& path);

        void bootstrapProject();
        void applyProject(const std::string& projectDir);

        void onEntitySelected(uint32_t entityID);
        // Raycast the terrain under the viewport cursor and paint one brush dab.
        void paintTerrain();

        // Play-in-Editor transport. startPlay clones the authored scene once per
        // player into PIE worlds (a listen server plus clients) and the viewport
        // tiles them; stopPlay discards every world. The authored scene and its
        // view are never rebound, so Stop needs no reversion pass.
        void startPlay(bool listenServer = false, int players = 1);
        void stopPlay();

    private:
        // Draws the File / Window menu bar, into the current window.
        void renderMenuBar();

        // Loads a scene from an absolute path and rebinds the editor to it.
        bool openScene(const std::filesystem::path& absolutePath);

        // Points the editor view at `scene` and wires its asset / inspector
        // callbacks to this layer's modules, then hands the scene to the viewport.
        void bindEditorView(Ref<Scene> scene);

        // Where the Create Entity menu drops a new entity: the terrain point on the
        // view axis, else a standoff ahead of the eye so nothing spawns on top of
        // the camera (invisible, and it would turn with the view).
        ve::Vec3 newEntityPlacement();

        // A scene being deserialized across frames. The serializer owns the
        // parsed document and the entity cursor, so the task is just identity.
        struct PendingSceneLoad {
            PendingSceneLoad(Ref<Scene> scene, std::string name, std::filesystem::path path)
                : loader(scene), name(std::move(name)), path(std::move(path)) {}

            SceneSerializer loader;
            std::string name;
            std::filesystem::path path;
        };

        // beginSceneLoad parses now and returns; stepSceneLoad commits a slice
        // per frame; finishSceneLoad binds the result and completes the switch.
        void beginSceneLoad(const std::filesystem::path& absolutePath, const std::string& name);
        void stepSceneLoad();
        void finishSceneLoad(Ref<Scene> scene, std::string name, std::filesystem::path path);
        void renderSceneLoadOverlay();

        // PIE tile layout: one tile per world, hover picks the focused one.
        void renderPieViewport(float originX, float originY, float width, float height);

    private:
        FileBrowser m_fileBrowser;
        // Last AssetLibrary revision the file browser was told about. Anything that
        // writes an asset bumps the library's counter, so comparing it here catches
        // writes the editor did not make itself.
        uint64_t m_seenAssetRevision = 0;

        EditorViewController m_editorView;
        SceneView m_sceneView;

        // Hosts the .veasset editors (material graph, layer stack, material layer,
        // noise graph, texture viewer).
        AssetEditorHost m_assetEditors;
        // Plain .json files open here; JSON is not an asset kind, so this owns the
        // file directly instead of going through ResourceManager.
        JsonEditorPanel m_jsonEditor;
        // The editor's modal dialogs (Save / Load scene, New / Open project,
        // Package). Drives its work back through callbacks this layer sets.
        EditorDialogs m_dialogs;

        ViewportToolbar m_toolbar;
        ViewportOverlays m_overlays;

        // Scene + project identity and terrain-data persistence, plus the editor
        // camera sidecar. Neither decides the ORDER of camera saves around a scene
        // switch -- this layer does.
        SceneDocument m_document;
        EditorCameraStore m_cameraStore;

        // Chat + tool console. Owns the AgentSession, so its shutdown() is the
        // one thing that must run before the layer goes away.
        AiPanel m_aiPanel;
        bool m_showAi = false;

        // Bird's-eye tile grid, opened from the terrain system inspector or the
        // Window menu. Holds no scene; the current one is passed in each frame.
        TerrainMapPanel m_terrainMap;
        bool m_showTerrainMap = false;

        // Flat catalogue of every asset under content/, opened from the Window
        // menu.
        AssetManagerPanel m_assetManager;
        bool m_showAssetManager = true;

        // Shared selection: the outliner and viewport picking write it, the
        // properties panel and the gizmo read it.
        EntitySelection m_selection;

        // Viewport-relative cursor, in the space the overlays use for picking and
        // the terrain brush ring.
        glm::vec2 m_mouseViewportPos = { 0.0f, 0.0f };

        // While set, the editor is busy loading: onUpdate only steps the load,
        // and the overlay blocks input until the new scene lands.
        std::optional<PendingSceneLoad> m_pendingLoad;

        // Terrain material paint brush, driven from the TerrainSystem inspector.
        // While m_showTerrainBrush is on, LMB in the viewport paints instead of
        // picking; m_terrainPainting tracks a stroke so drags keep painting.
        TerrainEditor m_terrainEditor;
        bool m_showTerrainBrush = false;
        bool m_terrainPainting = false;

        // Play-in-Editor session. While live the viewport tiles its worlds and
        // the editor panels are locked.
        PieSession m_pie;
    };

}
