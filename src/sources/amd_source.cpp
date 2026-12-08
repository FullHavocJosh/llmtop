#include "sources/amd_source.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <system_error>

#ifdef LLMTOP_HAVE_LIBDRM
#include <amdgpu.h>
#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <thread>
#endif

namespace llmtop {
namespace {

namespace fs = std::filesystem;

struct Reading {
  std::uint64_t mem_used = 0, mem_total = 0;
  int util = -1, temp = -1, sm_clock = -1, mem_clock = -1;
  double power_w = -1, power_limit_w = 0;
};

// First line of a sysfs file. stdio, because reads may fail after a successful
// open ("Operation not supported") and that must not throw.
std::optional<std::string> read_line(const fs::path& path) {
  std::FILE* f = std::fopen(path.c_str(), "r");
  if (!f)
    return std::nullopt;
  char buf[128] = {};
  const bool ok = std::fgets(buf, sizeof(buf), f) != nullptr;
  std::fclose(f);
  if (!ok)
    return std::nullopt;
  std::string line = buf;
  while (!line.empty() && (line.back() == '\n' || line.back() == ' '))
    line.pop_back();
  return line;
}

std::optional<std::int64_t> read_number(const fs::path& path) {
  const auto line = read_line(path);
  if (!line)
    return std::nullopt;
  char* end = nullptr;
  const long long value = std::strtoll(line->c_str(), &end, 10);
  if (end == line->c_str())
    return std::nullopt;
  return value;
}

std::vector<fs::path> list_dir(const fs::path& dir) {
  std::vector<fs::path> out;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end;
       it.increment(ec))
    out.push_back(it->path());
  return out;
}

bool is_card_name(const std::string& name) {
  return name.size() > 4 && name.starts_with("card") &&
         name.find_first_not_of("0123456789", 4) == std::string::npos;
}

std::vector<AmdSource::Card> find_cards() {
  std::vector<AmdSource::Card> cards;
  for (const fs::path& entry : list_dir("/sys/class/drm")) {
    if (!is_card_name(entry.filename().string()))
      continue;
    const fs::path device = entry / "device";
    if (read_line(device / "vendor") != "0x1002")
      continue;
    std::error_code ec;
    const fs::path driver = fs::read_symlink(device / "driver", ec);
    if (driver.filename() != "amdgpu" &&
        !fs::exists(device / "mem_info_vram_total", ec))
      continue;

    AmdSource::Card card;
    card.device = device;
    card.pci_address = fs::canonical(device, ec).filename().string();
    std::string address = card.pci_address;
    if (address.starts_with("0000:"))
      address.erase(0, 5);
    card.name = "AMD GPU " + read_line(device / "device").value_or("unknown") +
                " [" + address + "]";
    cards.push_back(std::move(card));
  }
  std::sort(cards.begin(), cards.end(),
            [](const AmdSource::Card& a, const AmdSource::Card& b) {
              return a.pci_address < b.pci_address;
            });
  return cards;
}

bool has_nvidia_display() {
  for (const fs::path& device : list_dir("/sys/bus/pci/devices")) {
    if (read_line(device / "vendor") != "0x10de")
      continue;
    if (read_line(device / "class").value_or("").starts_with("0x03"))
      return true;
  }
  return false;
}

void read_hwmon(const fs::path& device, Reading& r) {
  for (const fs::path& hwmon : list_dir(device / "hwmon")) {
    if (!hwmon.filename().string().starts_with("hwmon"))
      continue;
    if (auto v = read_number(hwmon / "temp1_input"))
      r.temp = static_cast<int>(*v / 1000);
    if (auto v = read_number(hwmon / "freq1_input"))
      r.sm_clock = static_cast<int>(*v / 1000000);
    if (auto v = read_number(hwmon / "freq2_input"))
      r.mem_clock = static_cast<int>(*v / 1000000);
    auto power = read_number(hwmon / "power1_average");
    if (!power)
      power = read_number(hwmon / "power1_input");
    if (power)
      r.power_w = static_cast<double>(*power) / 1e6;
    if (auto v = read_number(hwmon / "power1_cap"))
      r.power_limit_w = static_cast<double>(*v) / 1e6;
  }
}

Reading read_card(const AmdSource::Card& card) {
  Reading r;
  const auto used = read_number(card.device / "mem_info_vram_used");
  const auto total = read_number(card.device / "mem_info_vram_total");
  if (used && total) {
    r.mem_used = static_cast<std::uint64_t>(*used);
    r.mem_total = static_cast<std::uint64_t>(*total);
  }
  if (auto v = read_number(card.device / "gpu_busy_percent"))
    r.util = static_cast<int>(*v);
  read_hwmon(card.device, r);
  return r;
}

#ifdef LLMTOP_HAVE_LIBDRM
// Opens the card's render node and takes the marketing name from libdrm. Leaves
// the card untouched when that fails.
void open_drm(AmdSource::Card& card) {
  for (const fs::path& entry : list_dir(card.device / "drm")) {
    const std::string node = entry.filename().string();
    if (!node.starts_with("renderD"))
      continue;
    const int fd = open(("/dev/dri/" + node).c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0)
      return;
    std::uint32_t major = 0, minor = 0;
    amdgpu_device_handle dev = nullptr;
    if (amdgpu_device_initialize(fd, &major, &minor, &dev) != 0) {
      close(fd);
      return;
    }
    card.fd = fd;
    card.drm = dev;
    if (const char* marketing = amdgpu_get_marketing_name(dev))
      card.name = marketing + card.name.substr(card.name.rfind(" ["));
    return;
  }
}

// Fallback for cards without gpu_busy_percent: the share of samples with
// GRBM_STATUS.GUI_ACTIVE set (radeontop's method). One sleep covers all cards.
void sample_grbm(const std::vector<AmdSource::Card>& cards,
                 std::vector<Reading>& readings) {
  constexpr int kSamples = 50;
  constexpr unsigned kGrbmStatus = 0x8010 / 4;
  constexpr std::uint32_t kGuiActive = 1u << 31;

  std::vector<std::size_t> pending;
  for (std::size_t i = 0; i < cards.size(); ++i)
    if (readings[i].util < 0 && cards[i].drm)
      pending.push_back(i);
  if (pending.empty())
    return;

  std::vector<int> busy(cards.size()), good(cards.size());
  for (int s = 0; s < kSamples; ++s) {
    if (s > 0)
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    for (const std::size_t i : pending) {
      std::uint32_t value = 0;
      if (amdgpu_read_mm_registers(
              static_cast<amdgpu_device_handle>(cards[i].drm), kGrbmStatus, 1,
              0xffffffff, 0, &value) != 0)
        continue;
      ++good[i];
      if (value & kGuiActive)
        ++busy[i];
    }
  }
  for (const std::size_t i : pending)
    if (good[i] > 0)
      readings[i].util = busy[i] * 100 / good[i];
}
#endif

}  // namespace

bool AmdSource::should_use() {
  return !find_cards().empty() && !has_nvidia_display();
}

AmdSource::~AmdSource() {
#ifdef LLMTOP_HAVE_LIBDRM
  for (const Card& card : cards_) {
    if (!card.drm)
      continue;
    amdgpu_device_deinitialize(static_cast<amdgpu_device_handle>(card.drm));
    close(card.fd);
  }
#endif
}

void AmdSource::poll() {
  if (!attempted_) {
    attempted_ = true;
    cards_ = find_cards();
#ifdef LLMTOP_HAVE_LIBDRM
    for (Card& card : cards_)
      open_drm(card);
#endif
  }

  std::vector<Reading> readings;
  readings.reserve(cards_.size());
  for (const Card& card : cards_)
    readings.push_back(read_card(card));
#ifdef LLMTOP_HAVE_LIBDRM
  sample_grbm(cards_, readings);
#endif

  std::scoped_lock lock(state_.mutex);
  state_.gpu.available = !cards_.empty();
  if (cards_.empty()) {
    state_.gpu.status = "no AMD GPU found";
    return;
  }
  state_.gpu.status.clear();
  state_.gpu.driver_version = "amdgpu";
  state_.gpu.devices.resize(cards_.size());
  for (std::size_t i = 0; i < cards_.size(); ++i) {
    const Reading& r = readings[i];
    GpuDevice& d = state_.gpu.devices[i];
    d.name = cards_[i].name;
    d.mem_used = r.mem_used;
    d.mem_total = r.mem_total;
    d.util_pct = r.util;
    d.temp_c = r.temp;
    d.power_w = r.power_w;
    d.power_limit_w = r.power_limit_w;
    d.sm_clock_mhz = r.sm_clock;
    d.mem_clock_mhz = r.mem_clock;
    d.util_history.push(static_cast<float>(std::max(d.util_pct, 0)));
    d.vram_history.push(
        d.mem_total ? 100.0f * static_cast<float>(d.mem_used) /
                          static_cast<float>(d.mem_total)
                    : 0.0f);
  }
}

}  // namespace llmtop
