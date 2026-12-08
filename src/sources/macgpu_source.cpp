#include "sources/macgpu_source.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <sys/sysctl.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace llmtop {
namespace {

struct Reading {
  std::string name;
  std::int64_t cores = 0, util = 0, mem_used = 0;
};

CFTypeRef lookup(CFDictionaryRef dict, const char* key) {
  CFStringRef k = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
  CFTypeRef value = CFDictionaryGetValue(dict, k);
  CFRelease(k);
  return value;
}

std::int64_t number(CFDictionaryRef dict, const char* key) {
  CFTypeRef v = lookup(dict, key);
  std::int64_t out = -1;
  if (v && CFGetTypeID(v) == CFNumberGetTypeID())
    CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberSInt64Type, &out);
  return out;
}

std::string text_value(CFDictionaryRef dict, const char* key) {
  CFTypeRef v = lookup(dict, key);
  char buf[128] = {};
  if (v && CFGetTypeID(v) == CFStringGetTypeID() &&
      CFStringGetCString(static_cast<CFStringRef>(v), buf, sizeof(buf),
                         kCFStringEncodingUTF8))
    return buf;
  return "GPU";
}

std::vector<Reading> read_accelerators() {
  std::vector<Reading> out;
  io_iterator_t it = 0;
  if (IOServiceGetMatchingServices(kIOMainPortDefault,
                                   IOServiceMatching("IOAccelerator"),
                                   &it) != KERN_SUCCESS)
    return out;
  while (io_object_t entry = IOIteratorNext(it)) {
    CFMutableDictionaryRef props = nullptr;
    if (IORegistryEntryCreateCFProperties(entry, &props, kCFAllocatorDefault,
                                          0) == KERN_SUCCESS &&
        props) {
      CFTypeRef stats = lookup(props, "PerformanceStatistics");
      if (stats && CFGetTypeID(stats) == CFDictionaryGetTypeID()) {
        auto dict = static_cast<CFDictionaryRef>(stats);
        Reading r;
        r.name = text_value(props, "model");
        r.cores = number(props, "gpu-core-count");
        r.util = number(dict, "Device Utilization %");
        r.mem_used = number(dict, "Alloc system memory");
        out.push_back(r);
      }
      CFRelease(props);
    }
    IOObjectRelease(entry);
  }
  IOObjectRelease(it);
  return out;
}

std::uint64_t physical_memory() {
  std::uint64_t bytes = 0;
  std::size_t len = sizeof(bytes);
  sysctlbyname("hw.memsize", &bytes, &len, nullptr, 0);
  return bytes;
}

}  // namespace

void MacGpuSource::poll() {
  std::vector<Reading> readings = read_accelerators();
  std::uint64_t total = physical_memory();

  std::scoped_lock lock(state_.mutex);
  state_.gpu.available = !readings.empty();
  if (readings.empty()) {
    state_.gpu.status = "no IOAccelerator GPU found";
    return;
  }
  state_.gpu.devices.resize(readings.size());
  for (std::size_t i = 0; i < readings.size(); ++i) {
    const Reading& r = readings[i];
    GpuDevice& d = state_.gpu.devices[i];
    d.name = r.name;
    if (r.cores > 0)
      d.name += " (" + std::to_string(r.cores) + " cores)";
    d.util_pct = static_cast<int>(r.util);
    const bool has_mem = r.mem_used >= 0;
    d.mem_used = has_mem ? static_cast<std::uint64_t>(r.mem_used) : 0;
    d.mem_total = has_mem ? total : 0;  // unified memory
    d.temp_c = -1;
    d.power_w = -1;
    d.sm_clock_mhz = -1;
    d.mem_clock_mhz = -1;
    d.util_history.push(
        d.util_pct >= 0 ? static_cast<float>(d.util_pct) : 0.0f);
    d.vram_history.push(
        d.mem_total ? 100.0f * static_cast<float>(d.mem_used) /
                          static_cast<float>(d.mem_total)
                    : 0.0f);
  }
}

}  // namespace llmtop
