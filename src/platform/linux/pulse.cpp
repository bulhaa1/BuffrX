#include "pulse.h"

#include "../../shared/fs.h"

namespace bx {

bool pulse_ask(const std::vector<PulseQuestion>& questions, unsigned timeout_ms) {
  pa_mainloop* loop = pa_mainloop_new();
  pa_context* context = loop ? pa_context_new(pa_mainloop_get_api(loop), "BuffrX") : nullptr;
  std::vector<pa_operation*> asked;
  bool answered = false;
  if (context && pa_context_connect(context, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) >= 0) {
    const uint64_t until = uptime_ms() + timeout_ms;
    while (!answered && uptime_ms() < until) {
      const pa_context_state_t state = pa_context_get_state(context);
      if (!PA_CONTEXT_IS_GOOD(state)) break;
      if (state == PA_CONTEXT_READY) {
        if (asked.empty()) {
          for (const PulseQuestion& question : questions) asked.push_back(question(context));
        }
        answered = true;
        for (pa_operation* operation : asked) {
          if (operation && pa_operation_get_state(operation) == PA_OPERATION_RUNNING) answered = false;
        }
        if (answered) break;
      }
      if (pa_mainloop_prepare(loop, 100000) < 0 || pa_mainloop_poll(loop) < 0 || pa_mainloop_dispatch(loop) < 0) break;
    }
    for (pa_operation* operation : asked) {
      if (operation) pa_operation_unref(operation);
    }
    pa_context_disconnect(context);
  }
  if (context) pa_context_unref(context);
  if (loop) pa_mainloop_free(loop);
  return answered;
}

}  // namespace bx
