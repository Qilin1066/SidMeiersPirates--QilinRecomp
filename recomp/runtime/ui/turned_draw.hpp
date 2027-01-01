// What ImGui drew, turned by quarters with the picture under it (gfx/turned.hpp).
#pragma once

#include "imgui.h"

namespace qilin::ui {

inline void turn_draw(ImDrawData& data, int turns) {
    for (int k = 0; k < (turns & 3); ++k) {
        const float high = data.DisplaySize.y;
        for (ImDrawList* const list : data.CmdLists) {
            for (ImDrawVert& v : list->VtxBuffer) v.pos = ImVec2(high - v.pos.y, v.pos.x);
            for (ImDrawCmd& c : list->CmdBuffer) c.ClipRect = ImVec4(high - c.ClipRect.w, c.ClipRect.x, high - c.ClipRect.y, c.ClipRect.z);
        }
        data.DisplaySize = ImVec2(data.DisplaySize.y, data.DisplaySize.x);
        data.FramebufferScale = ImVec2(data.FramebufferScale.y, data.FramebufferScale.x);
    }
}

}  // namespace qilin::ui
