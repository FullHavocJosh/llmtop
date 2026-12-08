#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "sources/source.hpp"

namespace llmtop {

// AMD GPU telemetry from amdgpu's sysfs and hwmon files (Linux). Needs no
// root. Values that cannot be read are reported as unknown (see state.hpp).
class AmdSource final : public Source {
 public:
  struct Card {
    std::filesystem::path device;  // /sys/class/drm/cardN/device
    std::string pci_address;
    std::string name;
    // libdrm handle and render node, unused when built without libdrm.
    void* drm = nullptr;
    int fd = -1;
  };

  explicit AmdSource(AppState& state) : Source(state) {}
  ~AmdSource() override;

  void poll() override;

  // True when there is an AMD card and no NVIDIA display device.
  static bool should_use();

 private:
  bool attempted_ = false;
  std::vector<Card> cards_;
};

}  // namespace llmtop
