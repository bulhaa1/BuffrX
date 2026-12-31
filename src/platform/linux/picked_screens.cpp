// The screens a person picked in the desktop's own dialog (the ScreenCast portal), kept between captures and between starts.
#include "picked_screens.h"

#include <obs.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "../../engine/displays.h"
#include "../../shared/files.h"
#include "../../shared/json.h"
#include "../../shared/log.h"
#include "../../shared/fs.h"
#include "gamescope.h"
#include "graphics_display.h"

namespace bx {
namespace {

struct Picked {
  obs_source_t* source = nullptr;
  std::string type;
  std::string signature;
  bool seen = false;  // it has given a picture
  bool lost = false;  // which ended without anybody ending it
  bool refused = false;  // the desktop's question was closed without a choice
  uint64_t ended_at = 0;
  std::chrono::steady_clock::time_point started_at = std::chrono::steady_clock::now();
};
std::mutex g_picked_mutex;
std::map<std::string, Picked> g_picked;  // by the source's name: the capture, and one for each tile of "all displays"
std::string g_tokens_file;

std::string token_key(const std::string& type, const std::string& name) { return type + "/" + name; }

struct Saved {
  std::string token;
  std::string signature;
};

Json saved_tokens() {
  std::string error;
  Json tokens;
  std::ifstream file(g_tokens_file, std::ios::binary);
  if (file) Json::parse(std::string(std::istreambuf_iterator<char>(file), {}), tokens, error);
  return tokens.is_object() ? tokens : Json::object();
}
Saved saved_entry(const Json& tokens, const std::string& key) {
  const Json& entry = tokens[key];
  if (entry.is_object()) return {entry["token"].as_string(), entry["signature"].as_string()};
  return {entry.as_string(), std::string()};
}
void save_token(const std::string& key, const std::string& token, const std::string& signature) {
  Json tokens = saved_tokens();
  const Json& current = tokens[key];
  if (signature.empty()) {
    if (current.as_string() == token) return;
    tokens.set(key, Json(token));
  } else {
    if (current.is_object() && current["token"].as_string() == token && current["signature"].as_string() == signature)
      return;
    Json entry = Json::object();
    entry.set("token", Json(token));
    entry.set("signature", Json(signature));
    tokens.set(key, entry);
  }
  if (!g_tokens_file.empty() && !write_file_atomic(g_tokens_file, tokens.dump(2)))
    BX_LOG_WARN("the screen that was picked could not be kept for the next start");
}

// The settings of a source hold its token only after obs_source_save, which is also what says that there is a new one.
std::atomic<bool> g_reading{false};
void read_token(void* data) {
  auto* source = static_cast<obs_source_t*>(data);
  g_reading = true;
  obs_source_save(source);
  g_reading = false;
  obs_data_t* settings = obs_source_get_settings(source);
  const std::string token = obs_data_get_string(settings, "RestoreToken");
  obs_data_release(settings);
  const std::string name = obs_source_get_name(source);
  const std::string key = token_key(obs_source_get_unversioned_id(source), name);
  {
    std::lock_guard<std::mutex> lock(g_picked_mutex);
    const auto kept = g_picked.find(name);
    const std::string signature = kept != g_picked.end() ? kept->second.signature : std::string();
    save_token(key, token, signature);
  }
  obs_source_release(source);
}

// The desktop has answered, and each answer brings a new token. This is said just before the source writes it down, so it is read
// afterwards, on the thread libobs keeps for such work.
void picked_saved(void*, calldata_t* data) {
  auto* source = static_cast<obs_source_t*>(calldata_ptr(data, "source"));
  if (source && !g_reading) obs_queue_task(OBS_TASK_DESTROY, read_token, obs_source_get_ref(source), false);
}

bool session_closed(obs_source_t* source) {
  obs_data_t* facts = obs_source_get_private_settings(source);
  const bool closed = obs_data_get_bool(facts, "SessionClosed");
  obs_data_release(facts);
  return closed;
}
void let_go(Picked& picked) {
  signal_handler_disconnect(obs_source_get_signal_handler(picked.source), "save", picked_saved, nullptr);
  obs_source_release(picked.source);
}

}  // namespace

obs_source* picked_source(const char* type, const char* name, obs_data* settings, const std::string& signature) {
  Picked old;
  {
    std::lock_guard<std::mutex> lock(g_picked_mutex);
    const auto kept = g_picked.find(name);
    // One the desktop has closed (GNOME closes them all as it locks) never gives a picture again.
    if (kept != g_picked.end() && kept->second.type == type && kept->second.signature == signature && !session_closed(kept->second.source)) {
      obs_source_update(kept->second.source, settings);
      return obs_source_get_ref(kept->second.source);
    }
    if (kept != g_picked.end()) {
      old = kept->second;
      g_picked.erase(kept);
    }
    if (!gamescope_session()) {
      const Saved saved = saved_entry(saved_tokens(), token_key(type, name));
      if (!saved.token.empty() && (signature.empty() || saved.signature == signature))
        obs_data_set_string(settings, "RestoreToken", saved.token.c_str());
    }
  }
  if (old.source) let_go(old);
  obs_source_t* source = obs_source_create(type, name, settings, nullptr);
  if (!source) return nullptr;
  if (!gamescope_session()) signal_handler_connect(obs_source_get_signal_handler(source), "save", picked_saved, nullptr);
  std::lock_guard<std::mutex> lock(g_picked_mutex);
  g_picked[name] = Picked{obs_source_get_ref(source), type, signature};
  return source;
}

void wait_for_screen_question() {
  if (gamescope_session()) return;  // Game Mode has no screen question portal
  using namespace std::chrono;
  const auto started = steady_clock::now();
  for (;;) {
    {
      std::lock_guard<std::mutex> lock(g_picked_mutex);
      const Json tokens = saved_tokens();
      for (const auto& entry : tokens.fields())
        if (!saved_entry(tokens, entry.first).token.empty()) return;
      for (const auto& [name, picked] : g_picked)
        if (obs_source_get_width(picked.source) > 0) return;
      // The capture is made a moment after the hotkeys, and not at all where nothing is recorded from the screen.
      if (steady_clock::now() - started > (g_picked.empty() ? seconds(3) : seconds(60))) return;
    }
    std::this_thread::sleep_for(milliseconds(250));
  }
}

void begin_picked_screens(const std::string& data_root) {
  std::lock_guard<std::mutex> lock(g_picked_mutex);
  g_tokens_file = data_root + "/picked_screens.json";
}

void pick_screens_again(bool only_failed) {
  std::vector<Picked> dropped;
  {
    std::lock_guard<std::mutex> lock(g_picked_mutex);
    // Every kept answer goes, the one of the mode that is not in use too: it could bring back a screen the person just left.
    if (!only_failed && !g_tokens_file.empty()) write_file_atomic(g_tokens_file, "{}");
    for (auto entry = g_picked.begin(); entry != g_picked.end();) {
      if (only_failed) {
        if (obs_source_get_width(entry->second.source) > 0) {
          entry->second.lost = false;
          entry->second.ended_at = 0;
          entry->second.refused = false;
          ++entry;
          continue;
        }
        const bool ended = session_closed(entry->second.source);
        const bool first_frame_overdue =
            !entry->second.seen &&
            std::chrono::steady_clock::now() - entry->second.started_at > std::chrono::seconds(20);
        if (!first_frame_overdue && obs_source_active(entry->second.source) && !entry->second.refused && !ended) {
          ++entry;
          continue;
        }
      }
      dropped.push_back(entry->second);
      entry = g_picked.erase(entry);
    }
  }
  // Outside the lock: letting go may wait for a callback that takes it.
  for (Picked& picked : dropped) let_go(picked);
}

PickedScreens picked_screens_now(bool locked) {
  static int known = 0;               // desktop_returns() as last seen
  static uint64_t again_at = 0;       // the desktop's portal needs a moment after its compositor
  const uint64_t now = uptime_ms();
  std::vector<Picked> dropped;
  bool over = false;  // ended by the person
  bool refused = false, showing = false;
  {
    std::lock_guard<std::mutex> lock(g_picked_mutex);
    if (g_picked.empty()) return PickedScreens::fine;
    const int returns = desktop_returns();
    if (returns < 0) return PickedScreens::fine;
    if (returns != known) {
      known = returns;
      again_at = now + 3000;
      for (auto& [name, picked] : g_picked) picked.lost = picked.seen;
    }
    if (locked) {
      // GNOME closes every screen session as it locks. Nobody stopped sharing: the screen is asked for again after the unlock.
      for (auto& [name, picked] : g_picked) {
        if (!picked.seen || obs_source_get_width(picked.source) > 0) continue;
        picked.lost = true;
        picked.ended_at = 0;
        again_at = now + 1000;
      }
      return PickedScreens::fine;
    }
    bool lost = false;
    for (auto& [name, picked] : g_picked) {
      if (obs_source_get_width(picked.source) > 0) {
        picked.lost = false;
        picked.ended_at = 0;
        picked.refused = false;
        picked.seen = showing = true;
      } else if (!picked.lost && !again_at) {
        const bool ended = session_closed(picked.source);
        if (!picked.seen) {
          picked.refused = picked.refused || ended;
          refused = refused || picked.refused;
          continue;
        }
        // A desktop that goes away closes its sessions a moment before its connection: that is known at the next look.
        if (!ended) picked.lost = true;
        if (picked.lost) again_at = now + 3000;
        else if (!picked.ended_at) picked.ended_at = now;
        else if (now - picked.ended_at > 2000) over = true;
      }
      lost = lost || picked.lost;
    }
    refused = refused && !showing;  // of all the displays, those that were chosen go on
    if (!over && !refused) {
      if (!again_at || now < again_at) return PickedScreens::fine;
      again_at = 0;
      if (!lost) return PickedScreens::fine;
    }
    for (auto entry = g_picked.begin(); entry != g_picked.end();) {
      if (over ? !entry->second.ended_at || entry->second.lost : refused ? !entry->second.refused : !entry->second.lost) {
        ++entry;
        continue;
      }
      dropped.push_back(entry->second);
      entry = g_picked.erase(entry);
    }
  }
  // One that is kept for another mode is nobody's loss.
  const bool in_use = std::any_of(dropped.begin(), dropped.end(), [](const Picked& picked) { return obs_source_active(picked.source); });
  for (Picked& picked : dropped) let_go(picked);
  return !in_use ? PickedScreens::fine : over ? PickedScreens::ended : refused ? PickedScreens::refused : PickedScreens::lost;
}

void end_picked_screens() {
  std::map<std::string, Picked> dropped;
  {
    std::lock_guard<std::mutex> lock(g_picked_mutex);
    dropped.swap(g_picked);
  }
  for (auto& [name, picked] : dropped) let_go(picked);
}

}  // namespace bx
