// The capture-screen button of each lens: its parent when that parent is a button of its own, else its own id.
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

#include "camera/LensButtonGroup.h"

using namespace rawrcam::camera;

namespace {
LensRoute lens(const std::string& id, const std::string& parent = "none") {
    LensRoute route;
    route.lensId = id;
    route.parentButton = parent;
    route.cameraId = "2";
    return route;
}

std::string join(const std::vector<std::string>& groups) {
    std::string out;
    for (const auto& group : groups) out += (out.empty() ? "" : ",") + group;
    return out;
}
}  // namespace

int main() {
    // Every lens is a button of its own by default.
    assert(join(resolveLensButtonGroups({lens("a"), lens("b")})) == "a,b");
    // Children sit under their parent; the parent stays the button.
    assert(join(resolveLensButtonGroups({lens("a"), lens("b", "a"), lens("c", "a")})) == "a,a,a");
    // A parent that is not a root cannot take children: the child falls back to its own button.
    assert(join(resolveLensButtonGroups({lens("a"), lens("b", "a"), lens("c", "b")})) == "a,a,c");
    // Unknown parents and self-references fall back to the lens's own button.
    assert(join(resolveLensButtonGroups({lens("a", "missing"), lens("b", "b")})) == "a,b");
    // A cycle leaves both lenses as buttons: neither is a root.
    assert(join(resolveLensButtonGroups({lens("a", "b"), lens("b", "a")})) == "a,b");
    // Empty data, and a profile from before schema 3 (no parentButton), mean a button of its own.
    assert(resolveLensButtonGroups({}).empty());
    assert(join(resolveLensButtonGroups({lens("a", "")})) == "a");
    // The parent's optics are not consulted: a cross-optics parent is data like any other.
    assert(join(resolveLensButtonGroups({lens("main"), lens("tele", "main")})) == "main,main");
    std::puts("lens_button_group_test OK");
    return 0;
}
