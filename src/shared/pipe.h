// Local IPC for BuffrX: one named pipe, length-prefixed JSON frames, several clients.
//
// The engine owns the server; the UI shell and the editor shell are clients. Writes are per-client
// and guarded, reads happen on one thread per client, and a client that dies is dropped rather than
// waited on — a wedged UI must never stall capture. That last promise is why the server's I/O is
// overlapped: a synchronous write to a client that has stopped reading blocks forever once its pipe
// buffer fills, which stops the engine's tick, its tray, its hotkeys and every save. Writes carry a
// timeout instead, and a client that misses it is dropped.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>

#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <exception>
#include <stdexcept>

#include "log.h"
#include "pipe_frame.h"
#ifdef _WIN32
#include "pipe_win.h"
#else
#include "pipe_linux.h"
#endif

namespace bx {

// Runs `body` and turns an exception into a log line instead of the end of the process. A command
// that throws - a thread that could not be created, a bad allocation - must not take the engine
// with it: the tick, the watchdog and the hotkeys all keep working, and the user is told.
template <typename Body>
void guarded(const char* what, Body body) {
  try {
    body();
  } catch (const std::exception& error) {
    BX_LOG_ERROR("%s failed: %s", what, error.what());
  } catch (...) {
    BX_LOG_ERROR("%s failed with an unknown error", what);
  }
}

// How long a write may wait for a client to drain its pipe before that client is dropped. It only
// ever elapses when the client has stopped reading for ~45 s of broadcasts, so a live client never
// reaches it.
constexpr uint32_t kWriteTimeoutMs = 1000;
// How many commands may wait for a worker, and how many bytes together. A client that sends faster
// than the workers answer waits for room instead of growing the engine's memory: frames may be 32 MiB
// each, so a count alone would still allow gigabytes.
constexpr size_t kMaxPendingCommands = 256;
constexpr size_t kMaxPendingBytes = 64u * 1024u * 1024u;
// How many events may wait to be sent, and how many bytes together. A client that stopped reading costs at most this.
constexpr size_t kMaxPendingEvents = 256;
constexpr size_t kMaxPendingEventBytes = 32u * 1024u * 1024u;

inline bool pipe_write_frame(PipeHandle pipe, const std::string& payload) {
  if (payload.size() > kMaxFrameBytes) return false;
  const std::string frame = frame_bytes(payload);
  return pipe_write_exact(pipe, frame.data(), static_cast<uint32_t>(frame.size()));
}

// Blocking read of one frame. Returns false on disconnect or a malformed length.
inline bool pipe_read_frame(PipeHandle pipe, std::string& payload) {
  unsigned char header[4];
  if (!pipe_read_exact(pipe, header, 4)) return false;
  uint32_t length = 0;
  if (!frame_length(header, length)) return false;
  payload.resize(length);
  if (length == 0) return true;
  return pipe_read_exact(pipe, &payload[0], length);
}

class PipeServer {
public:
  using FrameHandler = std::function<void(int client, const std::string& payload)>;
  using CloseHandler = std::function<void(int client)>;
  // Called with a command that could not be queued in time, so the client gets an answer instead of
  // its slot being held until the workers catch up.
  using BusyHandler = std::function<void(int client, const std::string& payload)>;

  ~PipeServer() { stop(); }

  // Picks the commands that can take minutes (a Timeline save). They queue for a worker of their own.
  using LongTest = std::function<bool(const std::string& payload)>;

  bool start(const std::string& name, FrameHandler on_frame, CloseHandler on_close, BusyHandler on_busy = {},
             LongTest is_long = {}) {
    if (running_) return false;
    if (!listener_.open(name)) return false;
    on_frame_ = std::move(on_frame);
    on_close_ = std::move(on_close);
    on_busy_ = std::move(on_busy);
    is_long_ = std::move(is_long);
    running_ = true;
    // A fixed pool of slots, each with its own instance and its own thread parked on it. The editor
    // holds a connection for its whole life, so there has to be room for more than one client.
    start_slots(kSlots);
    // The commands themselves run on workers, not on the slot's thread. A command that takes its
    // time - a thumbnail, an export, a list of a big library - must not take the slot with it: a
    // slot busy with a slow command is an instance no client can reach, and four slow commands
    // leave the server answering nobody while the engine is perfectly alive.
    start_workers(kWorkers);
    if (is_long_) workers_.emplace_back([this] { worker_loop(pending_long_); });
    broadcaster_ = std::thread([this] { broadcast_loop(); });
    return true;
  }

  void stop() {
    if (!running_.exchange(false)) return;
    // What was already queued still goes out ("app.quit" is one): a client that does not read costs one write timeout.
    { std::lock_guard<std::mutex> lock(event_mutex_); }
    event_ready_.notify_all();
    if (broadcaster_.joinable()) broadcaster_.join();

    // The workers are told to stop and are waited for: a command still running when the server
    // goes is a command writing into a pipe that is closing.
    {
      std::lock_guard<std::mutex> lock(pending_mutex_);
      stopping_workers_ = true;
    }
    pending_ready_.notify_all();
    pending_room_.notify_all();
    for (std::thread& worker : workers_) {
      if (worker.joinable()) worker.join();
    }
    workers_.clear();

    std::vector<std::shared_ptr<Client>> clients;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (auto& entry : clients_) clients.push_back(entry.second);
      clients_.clear();
    }
    for (auto& client : clients) {
      client->closed = true;
      client->dropped = true;
      client->line.cancel();
    }
    // A reader thread detaches itself, so nobody joins one: stopping waits for them to retire
    // instead. The wait is bounded so a handler that refuses to return cannot hang shutdown.
    for (int i = 0; i < 200 && active_readers_.load() > 0; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    if (active_readers_.load() == 0) listener_.close();
  }

  // `client` is a connection id, as the frame handler received it. A reply to a client that has gone
  // goes nowhere: the slot it was on may be serving somebody else by now, and that somebody must not
  // receive an answer to a question it never asked.
  void send(int client, const std::string& payload) {
    std::shared_ptr<Client> target;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (auto& entry : clients_) {
        if (entry.second->connection.load() == client) {
          target = entry.second;
          break;
        }
      }
    }
    if (target) write_to(*target, client, payload);
  }

  void broadcast(const std::string& payload) {
    std::vector<std::pair<std::shared_ptr<Client>, int>> targets;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (auto& entry : clients_) {
        if (entry.second->connected) targets.emplace_back(entry.second, entry.second->connection.load());
      }
    }
    for (auto& target : targets) write_to(*target.first, target.second, payload);
  }

  // Sends an event to every client without making the caller wait: the window thread emits, and a client that stopped reading
  // would hold it for a second each time. Events keep their order. `status` replaces a status that has not gone out yet.
  void broadcast_async(const std::string& payload, bool status = false) {
    if (payload.size() > kMaxFrameBytes) return;
    {
      std::lock_guard<std::mutex> lock(event_mutex_);
      if (!running_) return;
      if (status) {
        latest_status_ = payload;
      } else {
        if (events_.size() >= kMaxPendingEvents || event_bytes_ + payload.size() > kMaxPendingEventBytes) {
          BX_LOG_WARN("the pipe's event queue is full; an event was not sent");
          return;
        }
        event_bytes_ += payload.size();
        events_.push_back(payload);
      }
    }
    event_ready_.notify_one();
  }

  size_t client_count() {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t count = 0;
    for (auto& entry : clients_) {
      if (entry.second->connected) ++count;
    }
    return count;
  }

  // How many clients were dropped for not draining their pipe. Exposed for the tests.
  uint64_t dropped_clients() const { return dropped_clients_; }

  bool running() const { return running_; }

private:
  struct Client {
    int id = 0;  // the slot's own number; the clients on it are told apart by `connection`
    // The connection on this slot right now, numbered across the whole server: a slot is reused, and
    // the engine keys its view of a client (its role, the editor) by this, not by the slot.
    std::atomic<int> connection{0};
    // Whether the current connection's end has been reported. Exactly one report per connection,
    // whether the client left on its own, was dropped for not reading, or the server stopped.
    std::atomic<bool> close_reported{true};
    PipeLine line;
    std::mutex write_mutex;
    std::atomic<bool> closed{false};
    // Whether this client was dropped for not reading. The slot lives on; the client does not.
    std::atomic<bool> dropped{false};
    // Whether a client is on this slot right now. The slot itself exists for as long as the server
    // does; what changes is whether somebody is connected to it.
    std::atomic<bool> connected{false};
  };

  // A client that could not be written to is not a client any more. The handle stays with the slot
  // thread: closing it here would pull the pipe out from under a connect that is still in flight,
  // and the thread's next use of it is an access violation rather than a shutdown.
  //
  // Waking the pending read is what retires the client: the thread wakes, sees the client gone
  // and re-arms the slot for the next one.
  void drop(Client& client) {
    if (client.dropped.exchange(true)) return;
    ++dropped_clients_;
    BX_LOG_WARN("the pipe server dropped a client that would not read");
    client.connected = false;
    client.line.drop_client();
    report_close(client, client.connection.load());
  }

  // Tells the engine a connection has ended, once.
  void report_close(Client& client, int connection) {
    if (client.close_reported.exchange(true)) return;
    if (on_close_) guarded("the pipe's close handler", [&] { on_close_(connection); });
  }

  // Writes one frame to the connection `connection`, if it is still the one on this slot.
  void write_to(Client& target, int connection, const std::string& payload) {
    // A slot with nobody on it has nothing to say. Writing to it would fail, and a failed write
    // drops the slot - so a broadcast would take the server's own spare capacity away from it.
    if (!target.connected || target.connection.load() != connection) return;
    std::lock_guard<std::mutex> write_lock(target.write_mutex);
    if (target.closed || !target.connected || target.connection.load() != connection) return;
    if (!target.line.write_frame(payload, kWriteTimeoutMs)) {
      drop(target);
    }
  }

  // A slot is one pipe instance and the thread that serves whoever connects to it.
  //
  // The server keeps a fixed number of slots, each parked in ConnectNamedPipe on its own instance.
  // A client that connects is served by the slot whose instance it landed on; when that client
  // goes, the slot re-arms the same instance and waits for the next one.
  //
  // The earlier shape - the accept loop made a new instance for every connection and handed it to a
  // new reader - had a window in which a client connected to an instance whose reader had already
  // exited, and nobody ever answered it. From the client's side that is an engine that has stopped
  // answering, and it showed up as the acceptance harness failing half its runs at the same command.
  // A fixed pool has no such window: every instance is always armed, and the thread that owns it
  // keeps serving.
  void start_slots(int count) {
    for (int i = 0; i < count; ++i) {
      auto client = std::make_shared<Client>();
      if (!client->line.create(listener_)) {
        BX_LOG_WARN("a pipe slot could not be created");
        continue;
      }
      client->id = next_client_++;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        clients_[client->id] = client;
      }
      ++active_readers_;
      // Detached at once, and nothing joins it: the thread owns its own handle and closes it when it
      // retires. Keeping the std::thread in the client meant the thread had to detach itself, and a
      // thread that detaches itself while the thread object is still being assigned is a race - and a
      // failed detach throws, which on a thread is the end of the process.
      std::thread([this, client] { slot_loop(client); }).detach();
    }
  }

  // Parks the slot on its instance until a client is there, then serves it, then repeats.
  void slot_loop(std::shared_ptr<Client> client) {
    std::string payload;
    bool first = true;
    while (!client->closed && running_) {
      if (!client->line.wait_for_client(first)) {
        // Stopping the server cancels the wait on every slot: that is a shutdown, said at info. A wait that failed while the
        // server runs is a fault.
        if (running_ && !client->closed) {
          BX_LOG_WARN("the pipe server's slot %d stopped waiting for a client", client->id);
        } else {
          BX_LOG_INFO("the pipe server's slot %d stopped waiting for a client", client->id);
        }
        break;
      }
      first = false;
      {
        // Under the write lock: a write that failed on the previous connection drops it while holding
        // this lock, and must never land on the connection that replaces it.
        std::lock_guard<std::mutex> write_lock(client->write_mutex);
        client->connection = next_connection_++;
        client->close_reported = false;
        client->dropped = false;
        client->connected = true;
      }
      // `dropped` too: a client can be dropped while this thread waits for a worker, when there is no read to cancel.
      while (!client->closed && !client->dropped && running_) {
        if (!client->line.read_frame(payload, &client->dropped)) {
          break;
        }
        if (payload.empty()) continue;
        // The command goes to a worker; the slot keeps reading. A command that throws must not take
        // the engine with it: the tick, the watchdog and the hotkeys all keep working, and the
        // client is told the command failed.
        hand_to_worker(client->connection.load(), payload);
      }
      // The client is gone. Clear the connection and disconnect the pipe under `write_mutex` before
      // re-arming the slot, so no late write for this client can race DisconnectNamedPipe or land on the
      // next client that takes the slot.
      int departed = 0;
      {
        std::lock_guard<std::mutex> write_lock(client->write_mutex);
        departed = client->connection.load();
        client->connected = false;
        client->connection = 0;
        client->line.disconnect_client();
      }
      // Said out loud: the slot is about to serve somebody else, and the engine still thinks of this
      // connection as an editor or an interface until it is told otherwise.
      report_close(*client, departed);
      if (client->closed || !running_) break;
    }
    client->closed = true;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      clients_.erase(client->id);
    }
    int departed = 0;
    {
      // Under the write lock: a worker may be inside WriteFile on this handle, and closing it there
      // is an access violation on a handle Windows may already have recycled.
      std::lock_guard<std::mutex> write_lock(client->write_mutex);
      departed = client->connection.load();
      client->connected = false;
      client->connection = 0;
      client->line.close();
    }
    report_close(*client, departed);
    --active_readers_;
  }

  // Queues a command for a worker. A client that sends faster than the workers answer waits here once
  // the queue is full: the memory a client can make the engine hold stays bounded, and the wait lands
  // on that client's own slot, never on the engine or on another client. The wait is bounded, or one
  // flooding client would hold all four slots and every other client would get no answer at all: a
  // command that still has no room is refused through the busy handler instead.
  void hand_to_worker(int client, const std::string& payload) {
    const bool slow = is_long_ && is_long_(payload);
    {
      std::unique_lock<std::mutex> lock(pending_mutex_);
      const bool room = pending_room_.wait_for(lock, std::chrono::seconds(2), [&] {
        return stopping_workers_ || (pending_.size() + pending_long_.size() < kMaxPendingCommands &&
                                     pending_bytes_ + payload.size() <= kMaxPendingBytes);
      });
      // Shutting down: the pipe this answer would go to is closing.
      if (stopping_workers_) return;
      if (!room) {
        lock.unlock();
        if (on_busy_) guarded("the pipe's busy handler", [&] { on_busy_(client, payload); });
        return;
      }
      pending_bytes_ += payload.size();
      (slow ? pending_long_ : pending_).push_back({client, payload});
    }
    // All of them: the two kinds of worker wait on one signal, and waking one could wake the wrong kind.
    pending_ready_.notify_all();
  }

  // The worker's loop: take a command, run it, take the next.
  void worker_loop(std::deque<std::pair<int, std::string>>& queue) {
    for (;;) {
      int client = 0;
      std::string payload;
      {
        std::unique_lock<std::mutex> lock(pending_mutex_);
        pending_ready_.wait(lock, [&] { return stopping_workers_ || !queue.empty(); });
        if (stopping_workers_ && queue.empty()) return;
        if (queue.empty()) continue;
        client = queue.front().first;
        payload = queue.front().second;
        pending_bytes_ -= payload.size();
        queue.pop_front();
      }
      pending_room_.notify_one();
      if (on_frame_) guarded("a command", [&] { on_frame_(client, payload); });
    }
  }

  void broadcast_loop() {
    for (;;) {
      std::string payload;
      {
        std::unique_lock<std::mutex> lock(event_mutex_);
        event_ready_.wait(lock, [&] { return !running_ || !events_.empty() || !latest_status_.empty(); });
        if (!events_.empty()) {
          payload = std::move(events_.front());
          events_.pop_front();
          event_bytes_ -= payload.size();
        } else if (!latest_status_.empty()) {
          payload.swap(latest_status_);
        } else {
          return;
        }
      }
      broadcast(payload);
    }
  }

  void start_workers(int count) {
    for (int i = 0; i < count; ++i) {
      workers_.emplace_back([this] { worker_loop(pending_); });
    }
  }

  PipeListener listener_;
  FrameHandler on_frame_;
  CloseHandler on_close_;
  BusyHandler on_busy_;
  LongTest is_long_;
  std::atomic<bool> running_{false};
  std::atomic<int> next_client_{1};
  std::atomic<int> next_connection_{1};
  std::atomic<uint64_t> dropped_clients_{0};
  std::atomic<int> active_readers_{0};
  std::mutex mutex_;
  std::map<int, std::shared_ptr<Client>> clients_;
  // The commands waiting for a worker.
  std::deque<std::pair<int, std::string>> pending_;
  std::deque<std::pair<int, std::string>> pending_long_;
  size_t pending_bytes_ = 0;
  std::mutex pending_mutex_;
  std::condition_variable pending_ready_;
  std::condition_variable pending_room_;
  bool stopping_workers_ = false;
  std::vector<std::thread> workers_;
  std::thread broadcaster_;
  std::mutex event_mutex_;
  std::condition_variable event_ready_;
  std::deque<std::string> events_;
  std::string latest_status_;
  size_t event_bytes_ = 0;
  // How many clients can be served at once. The editor holds one connection for its whole life, the
  // interface is in-process, and a probe may want one as well: four is room for all of them.
  static constexpr int kSlots = 4;
  // How many commands run at once. Two is enough that one slow command (a thumbnail, an export)
  // does not hold up the rest, and small enough that the engine is not doing the work twice.
  static constexpr int kWorkers = 2;
};

class PipeClient {
public:
  ~PipeClient() { disconnect(); }

  bool connect(const std::string& name, uint32_t timeout_ms = 5000) {
    disconnect();
    pipe_ = pipe_connect(name, timeout_ms);
    return connected();
  }

  bool connected() const { return pipe_ != no_pipe(); }
  PipeHandle handle() const { return pipe_; }

  bool send(const std::string& payload) { return connected() && pipe_write_frame(pipe_, payload); }
  bool receive(std::string& payload) { return connected() && pipe_read_frame(pipe_, payload); }

  void disconnect() {
    if (connected()) pipe_close(pipe_);
    pipe_ = no_pipe();
  }

private:
  PipeHandle pipe_ = no_pipe();
};

}  // namespace bx
