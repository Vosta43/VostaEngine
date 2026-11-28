#include "SceneOutlinerPanel.h"

#include "imgui.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace ve {

SceneOutliner::SceneOutliner(const Ref<Scene>& sceneContext)
    : m_sceneContext(sceneContext)
{
}

namespace {

// Entity ids as multi-select keys: offset by one so an id of 0 stays a valid
// key (ImGuiID 0 means "none" to the selection helpers).
ImGuiID toStorageId(uint32_t entityId) { return static_cast<ImGuiID>(entityId) + 1u; }
uint32_t fromStorageId(ImGuiID storageId) { return static_cast<uint32_t>(storageId - 1u); }

}

void SceneOutliner::onGuiRender(EntitySelection& selection)
{
    ImGui::Begin("Scene Outliner");

    if (m_locked) {
        ImGui::TextDisabled("Play mode: scene editing is disabled.");
        ImGui::End();
        return;
    }

    ImVec2 windowSize = ImGui::GetContentRegionAvail();
    float buttonHeight = ImGui::GetFrameHeightWithSpacing();

    ImGui::BeginChild("EntityList", ImVec2(windowSize.x, windowSize.y - buttonHeight), false);
    {
        std::vector<uint32_t> ids = m_sceneContext->getRegistry().each();

        // O(1) liveness check: a destroyed entity's slot keeps an invalid id.
        auto isLive = [this](uint32_t id) {
            return m_sceneContext->getEntity(id).getId() != 0xFFFFFFFFu;
        };

        // The multi-select helpers work in list indices and convert them to our
        // storage keys through this adapter.
        m_outlinerSelection.UserData = (void*)&ids;
        m_outlinerSelection.AdapterIndexToStorageId = [](ImGuiSelectionBasicStorage* self, int idx) -> ImGuiID {
            const auto* list = static_cast<const std::vector<uint32_t>*>(self->UserData);
            if (idx < 0 || static_cast<size_t>(idx) >= list->size())
                return 0;
            return toStorageId((*list)[static_cast<size_t>(idx)]);
        };

        // Mirror a selection made elsewhere (viewport pick, spawn, play-mode
        // clear) into the outliner, and drop ids whose entity was deleted.
        bool drifted = false;
        {
            void* it = nullptr;
            ImGuiID storageId = 0;
            size_t selectedCount = 0;
            while (m_outlinerSelection.GetNextSelectedItem(&it, &storageId)) {
                ++selectedCount;
                if (!isLive(fromStorageId(storageId))) {
                    drifted = true;
                    break;
                }
            }
            if (!drifted && selectedCount != selection.ids.size())
                drifted = true;
            if (!drifted) {
                for (uint32_t id : selection.ids) {
                    if (!m_outlinerSelection.Contains(toStorageId(id))) {
                        drifted = true;
                        break;
                    }
                }
            }
        }
        if (drifted) {
            m_outlinerSelection.Clear();
            for (uint32_t id : selection.ids)
                if (isLive(id))
                    m_outlinerSelection.SetItemSelected(toStorageId(id), true);
        }

        ImGuiMultiSelectFlags msFlags =
            ImGuiMultiSelectFlags_ClearOnEscape | ImGuiMultiSelectFlags_ClearOnClickVoid |
            ImGuiMultiSelectFlags_BoxSelect1d;
        ImGuiMultiSelectIO* msIO =
            ImGui::BeginMultiSelect(msFlags, m_outlinerSelection.Size, (int)ids.size());
        m_outlinerSelection.ApplyRequests(msIO);

        // Scene mutations are recorded here and applied after the selection has
        // been read back, so the list and the storage agree for this frame.
        uint32_t clickedId = UINT32_MAX;
        std::vector<uint32_t> pendingDelete;
        std::vector<uint32_t> pendingDuplicate;

        for (size_t i = 0; i < ids.size(); ++i) {
            const uint32_t entityId = ids[i];
            ImGui::PushID(static_cast<int>(entityId));

            std::string label;
            if (m_sceneContext->getRegistry().has<NameComponent>(entityId)) {
                label = m_sceneContext->getRegistry().get<NameComponent>(entityId).name;
            } else {
                label = "Unnamed Entity";
            }

            const ImGuiID storageId = toStorageId(entityId);
            // Default size: Selectable fills the remaining width on its own.
            // A negative width is unsupported and yields a zero-width row.
            ImGui::SetNextItemSelectionUserData(static_cast<ImGuiSelectionUserData>(i));
            if (ImGui::Selectable(label.c_str(), m_outlinerSelection.Contains(storageId))) {
                clickedId = entityId;
            }

            // Right-click selects the row (ImGui's default inside a multi-select)
            // and opens its context menu; remember which row for the active entity.
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
                clickedId = entityId;

            if (ImGui::BeginPopupContextItem()) {
                // The right-click selection lands at EndMultiSelect, so this
                // frame's storage cannot answer "was this row already selected".
                const bool wholeSelection = selection.size() > 1 && selection.contains(entityId);

                if (ImGui::MenuItem("Delete"))
                    pendingDelete = wholeSelection ? selection.ids : std::vector<uint32_t>{ entityId };
                if (ImGui::MenuItem("Copy"))
                    pendingDuplicate = wholeSelection ? selection.ids : std::vector<uint32_t>{ entityId };
                ImGui::EndPopup();
            }

            ImGui::PopID();
        }

        msIO = ImGui::EndMultiSelect();
        m_outlinerSelection.ApplyRequests(msIO);

        // Read the resulting selection back in list order.
        std::vector<uint32_t> newIds;
        newIds.reserve(static_cast<size_t>(m_outlinerSelection.Size));
        for (uint32_t id : ids)
            if (m_outlinerSelection.Contains(toStorageId(id)))
                newIds.push_back(id);

        // The active entity is the row just clicked; otherwise it survives if it
        // is still selected, and falls back to the last row.
        uint32_t newActive = selection.active;
        if (clickedId != UINT32_MAX)
            newActive = clickedId;
        if (std::find(newIds.begin(), newIds.end(), newActive) == newIds.end())
            newActive = newIds.empty() ? UINT32_MAX : newIds.back();
        selection.set(newIds, newActive);

        if (!pendingDelete.empty()) {
            for (uint32_t id : pendingDelete) {
                Entity e = m_sceneContext->getEntity(id);
                if (e.getId() != 0xFFFFFFFFu)
                    m_sceneContext->destroyEntity(e);
            }
            selection.clear();
            m_outlinerSelection.Clear();
        }

        if (!pendingDuplicate.empty()) {
            std::vector<uint32_t> copies;
            for (uint32_t id : pendingDuplicate) {
                Entity e = m_sceneContext->getEntity(id);
                if (e.getId() == 0xFFFFFFFFu) continue;
                copies.push_back(m_sceneContext->duplicateEntity(e).m_id);
            }
            if (!copies.empty()) {
                selection.set(copies, copies.back());
                m_outlinerSelection.Clear();
                for (uint32_t id : copies)
                    m_outlinerSelection.SetItemSelected(toStorageId(id), true);
            }
        }
    }
    ImGui::EndChild();

    ImGui::Separator();

    if (ImGui::Button("Create Entity", ImVec2(-1, 0))) {
        m_showEntityCreatePopup = true;
        m_prefabSearch[0] = '\0';
    }

    if (m_showEntityCreatePopup) {
        ImVec2 popupSize(200, 250);
        ImVec2 center = ImGui::GetMainViewport()->GetCenter();
        ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(popupSize, ImGuiCond_Appearing);
        ImGui::OpenPopup("Create Entity");
        if (ImGui::BeginPopupModal("Create Entity", &m_showEntityCreatePopup, ImGuiWindowFlags_NoResize)) {
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputTextWithHint("##prefabSearch", "Search...", m_prefabSearch, sizeof(m_prefabSearch));
            ImGui::Separator();

            std::string query = m_prefabSearch;
            std::transform(query.begin(), query.end(), query.begin(),
                [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

            const auto& prefabs = PrefabRegistry::get().list();

            // Categories in first-registration order, so BuiltinPrefabs.cpp stays
            // the single place that decides how the menu is grouped.
            std::vector<std::string> categories;
            for (const PrefabInfo& prefab : prefabs) {
                if (std::find(categories.begin(), categories.end(), prefab.category) == categories.end())
                    categories.push_back(prefab.category);
            }

            // One button per registered prefab, so the editor and the agent spawn
            // from the same templates. The scroll child keeps the list usable as it
            // grows past the fixed modal size.
            ImGui::BeginChild("##prefabs");
            for (const std::string& category : categories) {
                std::vector<const PrefabInfo*> visible;
                for (const PrefabInfo& prefab : prefabs) {
                    if (prefab.category != category) continue;

                    std::string name = prefab.displayName;
                    std::transform(name.begin(), name.end(), name.begin(),
                        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    if (name.find(query) == std::string::npos) continue;
                    visible.push_back(&prefab);
                }
                if (visible.empty()) continue;

                ImGui::TextDisabled("%s", category.c_str());
                for (const PrefabInfo* prefab : visible) {
                    if (ImGui::Button(prefab->displayName.c_str(), ImVec2(-1.0f, 0.0f))) {
                        Entity spawned = m_spawnPlacement
                            ? PrefabRegistry::get().spawnAt(prefab->key, *m_sceneContext, m_spawnPlacement())
                            : PrefabRegistry::get().spawn(prefab->key, *m_sceneContext);
                        if (spawned.getId() != 0xFFFFFFFFu)
                            selection.setSingle(spawned.getId());
                    }
                }
            }
            ImGui::EndChild();
            ImGui::EndPopup();
        }
    }

    ImGui::End();
}

} // namespace ve
