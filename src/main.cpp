#include <Geode/Geode.hpp>
#include <Geode/modify/CCEGLView.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/ui/Notification.hpp>

#include "imgui_hook/ImGuiManager.hpp"

using namespace geode::prelude;

// Render the ImGui overlay right before the game presents the frame.
class $modify(GDSRView, CCEGLView) {
    void swapBuffers() {
        auto fs = this->getFrameSize();
        ImGuiManager::get().renderFrame(static_cast<int>(fs.width),
                                        static_cast<int>(fs.height));
        CCEGLView::swapBuffers();
    }
};

// Swallow gameplay input only while the studio is actively open, and only on
// press. Releases must reach the game so a jump held when the studio opened is
// not left stuck down.
class $modify(GDSRGameLayer, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        if (down && ImGuiManager::get().isVisible())
            return;
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }
};

$on_mod(Loaded) {
    log::info("GDSR-Next loaded. Press F8 in-game to open the studio window.");
    if (auto* n = Notification::create("GDSR-Next loaded - press F8 to open",
                                       NotificationIcon::Info, 3.0f)) {
        n->show();
    }
}
