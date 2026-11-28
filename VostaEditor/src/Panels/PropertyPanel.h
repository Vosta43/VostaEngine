#pragma once
#include <VostaEngine.h>

#include "Selection.h"

#include <functional>

namespace ve {

class PropertyPanel {
public:
    PropertyPanel() = default;
    PropertyPanel(const Ref<Scene>& sceneContext);

    // Selection is by reference so a tile-neighbour button can jump to another
    // terrain, the same way the outliner does. With more than one entity the
    // panel edits the active entity's values and broadcasts every change to the
    // rest of the selection.
    void onGuiRender(EntitySelection& selection);

    // While locked the panel renders no editing UI (a play session is live).
    void setLocked(bool locked) { m_locked = locked; }

    // Callback invoked when the user clicks "Open Editor" next to a material.
    using OpenMaterialEditorFn = std::function<void(AssetHandle)>;
    void setOnOpenMaterialEditor(OpenMaterialEditorFn callback) { m_onOpenMaterialEditor = std::move(callback); }
    // Callback invoked when the user clicks "Edit" next to a material layer.
    void setOnOpenMaterialLayerEditor(OpenMaterialEditorFn callback) { m_onOpenMaterialLayerEditor = std::move(callback); }

    // Callback invoked when the user clicks "Open Terrain Map" in the terrain
    // system inspector.
    using OpenTerrainMapFn = std::function<void()>;
    void setOnOpenTerrainMap(OpenTerrainMapFn callback) { m_onOpenTerrainMap = std::move(callback); }

    // Draws the terrain paint-brush section inline in the TerrainSystem block.
    // The brush spans the whole terrain, so it needs no tile selection. Its state
    // lives with the editor layer (which also consumes it for viewport input), so
    // this is a draw callback, not a state handoff.
    using TerrainBrushFn = std::function<void(Scene&)>;
    void setOnDrawTerrainBrush(TerrainBrushFn callback) { m_onDrawTerrainBrush = std::move(callback); }

private:
    // Multi-entity editing: shared components only, values from the active
    // entity, edits broadcast through ReflectionProperty::assign.
    void drawMultiSelection(EntitySelection& selection);

    // Dispatch drawProperty by uiType (extracted from the old if-else chain).
    // Returns true when the widget actually edited the value, which is what
    // multi-edit uses to decide whether to broadcast.
    bool drawProperty(const std::string& typeName, void* compPtr, const ReflectionProperty& prop);

    // Add Component list for a whole selection. An entry is offered unless every
    // target already owns it, and picking one defers the add for one frame.
    void drawAddComponentPopup(const std::vector<uint32_t>& targets);

    // Per-uiType drawers.
    bool drawDragProperty(const std::string& typeName, void* compPtr, const ReflectionProperty& prop);
    bool drawInputProperty(void* ptr, const ReflectionProperty& prop);
    bool drawBoolProperty(void* ptr, const ReflectionProperty& prop);
    bool drawComboProperty(void* ptr, const ReflectionProperty& prop);
    void drawMaterialProperty(void* ptr, const ReflectionProperty& prop);
    void drawTextureProperty(void* ptr);
    void drawSkyboxTextureProperty(void* ptr);
    // Generic row for uiType mesh/noise/terrain_rule/hud: label, search combo, clear.
    bool drawAssetHandleProperty(void* ptr, const ReflectionProperty& prop);

    // Component-level custom drawers.
    void drawStaticMeshComponent(uint32_t entityId, StaticMeshComponent* comp);
    void drawSoftBodyComponent(uint32_t entityId, SoftBodyComponent* comp);
    void drawTerrainComponent(uint32_t& entityId, TerrainComponent* comp);
    // The scene's shared terrain parameters: source, material, tile scale and
    // LOD. One per scene, so every edit re-bakes and re-places all tiles.
    void drawTerrainSystemComponent(TerrainSystemComponent* comp);
    void drawTerrainTiles(uint32_t& entityId, TerrainComponent* comp);

    // Re-bake after the user picks a terrain source, then reconcile the tile with
    // the grid so its coordinate matches where it actually sits.
    void applyTerrainSource(uint32_t entityId, TerrainComponent* comp);

    // Adds a RigidBodyComponent fitted to the entity's mesh AABB, or refits the
    // existing one. Sizes are baked from the current transform scale, because
    // the physics collider does not follow TransformComponent's scale.
    void fitColliderToMesh(uint32_t entityId);

    // Rewrites the entity's baked .veasset: weld on position/uv/normal, re-derive
    // tangents, re-bake the LOD ladder, then refill the live resource slot under
    // the same handle.
    void rebakeMeshAsset(uint32_t entityId);

    // Writes <mesh>.deform.veasset from the mesh's LOD2 -- only the vertices that
    // level references survive -- and assigns it to the component.
    void bakeDeformMeshAsset(uint32_t entityId);

    // Soft body lattice: half extents from the mesh's local AABB (the lattice
    // picks up the transform scale at runtime) and divisions from the target
    // beam length. Regenerates the assigned collision asset when there is one.
    void fitSoftBodyLatticeToMesh(uint32_t entityId);
    // Bakes the current generation parameters into a .veasset: the assigned one
    // when there is one, otherwise one named after the mesh. Registers it and
    // assigns the handle.
    bool writeCollisionAsset(uint32_t entityId);

    // Bakes a lattice that follows the mesh's own geometry: one node per
    // Target-Beam-Length bin of the mesh vertices, beams between neighbouring
    // bins, wheel submeshes turned into hubs and left out of the body.
    bool writeMeshLattice(uint32_t entityId);

    // Shared tail of both generators: write the spec to the assigned .veasset
    // (or a new one next to the mesh), register it and assign the handle.
    bool saveCollisionLattice(uint32_t entityId, const std::string& meshPath,
                              const SoftBodyLatticeSpec& spec);

    // Shared: texture selector with preview, search combo, and clear button.
    void drawTexturePropertyWidget(const std::string& label, AssetHandle& textureHandle, AssetHandle materialHandle);

    Ref<Scene> m_sceneContext;
    bool m_locked = false;
    OpenMaterialEditorFn m_onOpenMaterialEditor;
    OpenMaterialEditorFn m_onOpenMaterialLayerEditor;
    OpenTerrainMapFn m_onOpenTerrainMap;
    TerrainBrushFn m_onDrawTerrainBrush;

    // A tile edit spawns or destroys an entity, which reallocates the component
    // storage that this frame's component pointers were taken from. The request is
    // held for one frame and applied before the next snapshot is taken.
    enum class PendingTileOp { None, Add, Remove, EnsureSystem };
    PendingTileOp m_pendingTileOp = PendingTileOp::None;
    glm::ivec2 m_pendingTileCoord = glm::ivec2(0);

    // Same reason as the tile ops: generating a collider may add a component,
    // which reallocates the storage this frame's component pointers came from.
    uint32_t m_pendingFittedCollider = UINT32_MAX;

    // Soft body editor state: the box fit derives divisions from it and the
    // mesh bake uses it as its bin size (editor-only, not part of the component).
    float m_softBodyTargetBeamLength = 0.25f;

    // Component types present on every entity of the cached selection. Recomputed
    // only when the selection changes, and invalidated when a component is added.
    // Only names are cached: the editor's agent/tools can reallocate a component
    // pool while a selection is held, which would dangle cached pointers.
    std::vector<uint32_t>    m_sharedTypesForKey;
    std::vector<std::string> m_sharedTypes;

    // Multi-select "Add Component": adding to N entities reallocates the type's
    // pool, so the batch is held for one frame like the ops above.
    bool                  m_pendingMultiAdd = false;
    std::string           m_pendingAddTypeKey;
    std::vector<uint32_t> m_pendingAddIds;

    // Batch-add confirmation, so a slip cannot silently touch thousands of
    // entities (the editor has no undo).
    bool                  m_confirmAddOpen = false;
    std::string           m_confirmAddLabel;
    std::string           m_confirmAddTypeKey;
    std::vector<uint32_t> m_confirmAddIds;

    // "Add Component" popup state.
    bool m_showAddComponentPopup = false;
    char m_componentSearch[256] = "";
};

} // namespace ve
