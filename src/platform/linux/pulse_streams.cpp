#include "pulse_streams.h"

#include <cstdlib>
#include <cstring>

#include "../../shared/fs.h"
#include "platform_math.h"
#include "processes.h"

namespace bx {
namespace {

uint32_t number(pa_proplist* properties, const char* key) {
  const char* text = properties ? pa_proplist_gets(properties, key) : nullptr;
  return text ? static_cast<uint32_t>(std::strtoul(text, nullptr, 10)) : 0;
}

std::string leaf(const char* path) {
  const char* slash = path ? std::strrchr(path, '/') : nullptr;
  return slash ? slash + 1 : path ? path : "";
}

// WebKit plays a page's sound from a helper of its own, the same for every program that shows pages: the program is above it.
void name_stream(PlayingStream& stream, AutoProcessNode node) {
  stream.pid = node.pid;
  stream.exe = node.exe;
  AutoProcessNode above;
  for (int depth = 0; depth < 4 && process_node(node.parent_pid, above); ++depth) {
    if (node.exe.rfind("WebKit", 0) != 0 && node.exe != "bwrap") break;
    node = above;
  }
  if (node.exe.empty() || node.parent_pid <= 1 || node.exe.rfind("systemd", 0) == 0) return;
  stream.pid = node.pid;
  stream.exe = node.exe;
}

// A program names its own process, and one in a sandbox (Flatpak, Snap) names the number it has in there, which here is somebody
// else's or nobody's. So its number counts only when the program behind it is the one that plays; else the server's own does.
void find_process(PlayingStream& stream, uint32_t claimed, uint32_t seen, const std::string& binary) {
  AutoProcessNode node;
  if (claimed && process_node(claimed, node) && claimed_process_plays(node.exe, binary)) {
    name_stream(stream, node);
    return;
  }
  if (seen && process_node(seen, node) && seen_process_plays(node.exe)) {
    name_stream(stream, node);
    return;
  }
  stream.exe = binary;
}

}  // namespace

void PlayingStreams::ask(pa_context* context) {
  if (asking_) {
    again_ = true;
    return;
  }
  asking_ = true;
  again_ = false;
  client_pids_.clear();
  client_claimed_pids_.clear();
  sinks_.clear();
  reading_.clear();
  // The server answers in the order it is asked, so the streams come when the other two are known.
  for (pa_operation* operation : {pa_context_get_client_info_list(context, on_client, this),
                                  pa_context_get_sink_info_list(context, on_sink, this),
                                  pa_context_get_sink_input_info_list(context, on_stream, this)}) {
    if (operation) pa_operation_unref(operation);
  }
}

void PlayingStreams::on_client(pa_context*, const pa_client_info* info, int end, void* data) {
  if (end || !info) return;
  auto& self = *static_cast<PlayingStreams*>(data);
  self.client_pids_[info->index] = number(info->proplist, "pipewire.sec.pid");
  self.client_claimed_pids_[info->index] = number(info->proplist, PA_PROP_APPLICATION_PROCESS_ID);
}

void PlayingStreams::on_sink(pa_context*, const pa_sink_info* info, int end, void* data) {
  if (end || !info) return;
  static_cast<PlayingStreams*>(data)->sinks_[info->index] = Sink{info->name ? info->name : "", info->monitor_source_name ? info->monitor_source_name : ""};
}

void PlayingStreams::on_stream(pa_context* context, const pa_sink_input_info* info, int end, void* data) {
  auto& self = *static_cast<PlayingStreams*>(data);
  if (end) {
    self.asking_ = false;
    if (end > 0) {
      self.streams_.swap(self.reading_);
      self.answered_ = true;
    }
    if (self.again_) self.ask(context);
    else if (self.ready_) self.ready_();
    return;
  }
  if (!info) return;
  PlayingStream stream;
  stream.index = info->index;
  stream.active = !info->corked;
  stream.turned_down = info->mute || (info->has_volume && pa_cvolume_max(&info->volume) == PA_VOLUME_MUTED);
  const char* role = pa_proplist_gets(info->proplist, PA_PROP_MEDIA_ROLE);
  stream.event_sound = role && std::strcmp(role, "event") == 0;
  const auto client = self.client_pids_.find(info->client);
  uint32_t claimed = number(info->proplist, PA_PROP_APPLICATION_PROCESS_ID);
  // Plain PulseAudio may give the number to the connection only, not to each stream of it.
  if (!claimed) {
    const auto said = self.client_claimed_pids_.find(info->client);
    if (said != self.client_claimed_pids_.end()) claimed = said->second;
  }
  find_process(stream, claimed, client == self.client_pids_.end() ? 0 : client->second,
               leaf(pa_proplist_gets(info->proplist, PA_PROP_APPLICATION_PROCESS_BINARY)));
  const auto sink = self.sinks_.find(info->sink);
  if (sink != self.sinks_.end()) {
    stream.sink = sink->second.name;
    stream.monitor = sink->second.monitor;
  }
  self.reading_.push_back(std::move(stream));
}

bool hear_stream(pa_stream* recording, const PlayingStream& of, const pa_buffer_attr* attributes, pa_stream_flags_t flags) {
  return pa_stream_set_monitor_stream(recording, of.index) == 0 &&
         pa_stream_connect_record(recording, of.monitor.empty() ? nullptr : of.monitor.c_str(), attributes, flags) == 0;
}

}  // namespace bx
