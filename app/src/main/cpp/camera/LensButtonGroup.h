#pragma once

#include <string>
#include <vector>

#include "camera/CameraRouting.h"

namespace rawrcam::camera {

// Effective capture-screen button of every lens: its parent's id when that parent exists, is not the lens itself
// and is a root ("none"), else the lens's own id. Anything that cannot resolve (unknown id, a parent that sits
// under another lens, a cycle) degrades to the lens's own button, so a damaged profile still shows every lens.
inline std::vector<std::string> resolveLensButtonGroups(const std::vector<LensRoute>& lenses) {
    const auto isRoot = [](const LensRoute& lens) {
        return lens.parentButton.empty() || lens.parentButton == "none";
    };
    std::vector<std::string> groups;
    groups.reserve(lenses.size());
    for (const auto& lens : lenses) {
        std::string group = lens.lensId;
        if (!isRoot(lens) && lens.parentButton != lens.lensId) {
            for (const auto& parent : lenses) {
                if (parent.lensId != lens.parentButton) continue;
                if (isRoot(parent)) group = parent.lensId;
                break;
            }
        }
        groups.push_back(std::move(group));
    }
    return groups;
}

}  // namespace rawrcam::camera
