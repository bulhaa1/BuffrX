#include "speed_probe.h"

#include <obs.h>

#include <cstdint>
#include <thread>
#include <utility>

namespace bx {

namespace {

struct SpeedProbe {
  obs_output_t* output = nullptr;
  std::thread stop_thread;
};

const char* speed_probe_name(void*) { return "BuffrX speed probe"; }

void* speed_probe_create(obs_data_t*, obs_output_t* output) {
  auto* probe = new SpeedProbe;
  probe->output = output;
  return probe;
}

void speed_probe_destroy(void* data) {
  auto* probe = static_cast<SpeedProbe*>(data);
  if (probe->stop_thread.joinable()) probe->stop_thread.join();
  delete probe;
}

bool speed_probe_start(void* data) {
  auto* probe = static_cast<SpeedProbe*>(data);
  if (!obs_output_can_begin_data_capture(probe->output, 0)) return false;
  if (!obs_output_initialize_encoders(probe->output, 0)) return false;
  obs_output_begin_data_capture(probe->output, 0);
  return true;
}

void speed_probe_stop(void* data, uint64_t) {
  auto* probe = static_cast<SpeedProbe*>(data);
  if (probe->stop_thread.joinable()) probe->stop_thread.join();
  probe->stop_thread = std::thread([probe] { obs_output_end_data_capture(probe->output); });
}

void speed_probe_packet(void*, encoder_packet*) {}

}  // namespace

void register_speed_probe_output() {
  obs_output_info info{};
  info.id = "buffrx_speed_probe";
  info.flags = OBS_OUTPUT_VIDEO | OBS_OUTPUT_ENCODED;
  info.get_name = speed_probe_name;
  info.create = speed_probe_create;
  info.destroy = speed_probe_destroy;
  info.start = speed_probe_start;
  info.stop = speed_probe_stop;
  info.encoded_packet = speed_probe_packet;
  obs_register_output(&info);
}

}  // namespace bx
