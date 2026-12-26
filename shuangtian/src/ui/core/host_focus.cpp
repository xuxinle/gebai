#include "st/ui/core/host_focus.hpp"

#include <memory>

#include "st/ui/core/element.hpp"

namespace st::ui {

auto HostFocus::host_add_overlay(std::unique_ptr<Element> /*overlay*/, OverlayLayout /*layout*/)
    -> bool {
  return false;
}

}  // namespace st::ui
