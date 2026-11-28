#include "vepch.h"
#include "PanPanel.h"

#include "Gui/Vellum/Core/PaintContext.h"

#include <algorithm>

namespace ve::vellum {

    PanPanel::PanPanel(const glm::vec2& size)
        : m_size(size) {}

    void PanPanel::setSize(const glm::vec2& size) {
        m_size = size;
        invalidateDesiredSize();
    }

    glm::vec2 PanPanel::maxScrollOffset() const {
        if (m_children.empty())
            return glm::vec2(0.0f);
        const glm::vec2 content = m_children.front()->desiredSize();
        return {
            std::max(0.0f, content.x - m_rect.size.x),
            std::max(0.0f, content.y - m_rect.size.y)
        };
    }

    void PanPanel::setScrollOffset(const glm::vec2& offset) {
        const glm::vec2 limit = maxScrollOffset();
        m_scroll = {
            std::clamp(offset.x, 0.0f, limit.x),
            std::clamp(offset.y, 0.0f, limit.y)
        };
    }

    glm::vec2 PanPanel::computeDesiredSize() const {
        glm::vec2 content{ 0.0f };
        if (!m_children.empty())
            content = m_children.front()->desiredSize();

        return {
            m_size.x > 0.0f ? m_size.x : content.x,
            m_size.y > 0.0f ? m_size.y : content.y
        };
    }

    void PanPanel::arrange(const Rect& slot) {
        m_rect = slot;
        layoutContent();
    }

    void PanPanel::layoutContent() {
        if (m_children.empty())
            return;

        // The clamp runs after m_rect is known, so a scroll set before the first
        // arrange still lands inside the content once the slot arrives.
        setScrollOffset(m_scroll);

        Widget& content = *m_children.front();
        content.arrange({ m_rect.pos - m_scroll, content.desiredSize() });
    }

    void PanPanel::onPaint(PaintContext& ctx) {
        ctx.pushClip(m_rect);
        Widget::onPaint(ctx);
        ctx.popClip();
    }

    Reply PanPanel::onMouseDown(const glm::vec2& pos) {
        const glm::vec2 limit = maxScrollOffset();
        if (limit.x <= 0.0f && limit.y <= 0.0f)
            return Reply::unhandled();
        m_dragPos = pos;
        return Reply::handleAndCapture();
    }

    Reply PanPanel::onMouseMove(const glm::vec2& pos) {
        const glm::vec2 delta = pos - m_dragPos;
        m_dragPos = pos;
        if (delta.x != 0.0f || delta.y != 0.0f) {
            // The content follows the pointer: moving right increases its x, which
            // means scrolling back toward the start.
            setScrollOffset(m_scroll - delta);
            layoutContent();
        }
        return Reply::handle();
    }

    Reply PanPanel::onMouseUp(const glm::vec2&) {
        return Reply::handle();
    }

}
