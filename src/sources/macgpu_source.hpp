#pragma once

#include "sources/source.hpp"

namespace llmtop {

// Apple GPU telemetry from the IOAccelerator registry entry. Needs no root.
// Temperature, power and clocks are not published there and are marked n/a.
class MacGpuSource final : public Source {
 public:
  explicit MacGpuSource(AppState& state) : Source(state) {}

  void poll() override;
};

}  // namespace llmtop
