// The engine's real HDR output state, as `status.hdr` on the wire (docs/protocol.md).
#pragma once

#include "obs_host.h"
#include "../shared/json.h"

namespace bx {

inline Json hdr_status_json(const HdrOutputState& state) {
  Json json = Json::object();
  json.set("requested", Json(state.requested_mode));
  json.set("effective", Json(state.effective_mode));
  json.set("state", Json(state.policy_state));
  json.set("reason", Json(state.reason));
  json.set("pending", Json(state.pending));
  json.set("display_supported", Json(state.display_supported));
  json.set("source", Json(state.source));
  json.set("codec", Json(state.actual_codec));
  json.set("encoder", Json(state.encoder_id));
  json.set("profile", Json(state.encoder_profile));
  json.set("pixel_format", Json(state.pixel_format));
  json.set("colorspace", Json(state.colorspace));
  json.set("range", Json(state.range));
  return json;
}

}  // namespace bx
