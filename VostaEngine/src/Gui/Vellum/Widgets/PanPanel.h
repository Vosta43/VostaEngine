#pragma once

#include "Core/Core.h"
#include "Gui/Vellum/Core/Reply.h"
#include "Gui/Vellum/Core/Widget.h"

namespace ve::vellum {

    // A clipped viewport over one content child that the pointer drags to pan.
    // The panel shows its own size; when the content is larger, a press inside
    // captures the pointer and the content follows it until release. It owns the
    // drag only -- list-style wheel scrolling stays with ScrollPanel.
    class VE_API PanPanel : public Widget {
    public:
        explicit PanPanel(const glm::vec2& size = glm::vec2(0.0f));

        void setSize(const glm::vec2& size);

        void setScrollOffset(const glm::vec2& offset);
        glm::vec2 scrollOffset() const { return m_scroll; }
        glm::vec2 maxScrollOffset() const;

        void arrange(const Rect& slot) override;
        void onPaint(PaintContext& ctx) override;

        Reply onMouseDown(const glm::vec2& pos) override;
        Reply onMouseMove(const glm::vec2& pos) override;
        Reply onMouseUp(const glm::vec2& pos) override;

    protected:
        glm::vec2 computeDesiredSize() const override;

    private:
        void layoutContent();

        glm::vec2 m_size{ 0.0f };
        glm::vec2 m_scroll{ 0.0f };
        glm::vec2 m_dragPos{ 0.0f };
    };

}
