#pragma once
#include <VostaEngine.h>

#include "Selection.h"

#include "imgui.h"

#include <functional>
#include <utility>

namespace ve {

class SceneOutliner {
public:
    // Where a newly created entity should land, in chart space. Queried on the
    // click, so it can follow the viewport the host is showing.
    using SpawnPlacementFn = std::function<ve::Vec3()>;

    SceneOutliner() = default;
    SceneOutliner(const Ref<Scene>& sceneContext);

    // Unset = the prefab's own transform (the origin for most templates).
    void setSpawnPlacement(SpawnPlacementFn fn) { m_spawnPlacement = std::move(fn); }

    // Renders the entity list and create-entity popup. The selection is
    // read/write: clicking, Ctrl/Shift-clicking or box-selecting rows updates it,
    // and a selection made elsewhere (viewport pick) is mirrored back into the
    // list the next frame.
    void onGuiRender(EntitySelection& selection);

    // While locked the panel renders no editing UI (a play session is live).
    void setLocked(bool locked) { m_locked = locked; }

private:
    Ref<Scene> m_sceneContext;
    SpawnPlacementFn m_spawnPlacement;
    bool m_showEntityCreatePopup = false;
    bool m_locked = false;
    char m_prefabSearch[64] = {};

    // Multi-select state. Kept as ImGuiID keys (entity id + 1) so the ImGui
    // helpers can drive range/box selection; reconciled against the shared
    // EntitySelection once per frame.
    ImGuiSelectionBasicStorage m_outlinerSelection;
};

} // namespace ve
