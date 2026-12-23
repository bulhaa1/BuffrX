// Test-only fake AMF encoders. The parsers are pure so a unit test can call them without libobs.
#pragma once

#include <string>

namespace bx {

enum class TestEncoderMode {
  ok,
  absent,
  createfail,
  max,
  crash,
  fault,
  die,
  silent,
  block,
  slowcreate,
};

struct TestEncoderSpec {
  TestEncoderMode mode = TestEncoderMode::ok;
  // max:W -> first=W; die:N -> first=N; block:N:MS -> first=N, second=MS; slowcreate:MS -> first=MS.
  int first = 0;
  int second = 0;
  int limit = 0;  // xK: first K creates misbehave; 0 means every create.
  bool unreadable = false;
};

inline const char* test_encoder_mode_name(TestEncoderMode mode) {
  switch (mode) {
    case TestEncoderMode::ok: return "ok";
    case TestEncoderMode::absent: return "absent";
    case TestEncoderMode::createfail: return "createfail";
    case TestEncoderMode::max: return "max";
    case TestEncoderMode::crash: return "crash";
    case TestEncoderMode::fault: return "fault";
    case TestEncoderMode::die: return "die";
    case TestEncoderMode::silent: return "silent";
    case TestEncoderMode::block: return "block";
    case TestEncoderMode::slowcreate: return "slowcreate";
  }
  return "ok";
}

inline std::string test_encoder_mode_text(const TestEncoderSpec& spec) {
  std::string text = test_encoder_mode_name(spec.mode);
  switch (spec.mode) {
    case TestEncoderMode::max:
    case TestEncoderMode::die:
    case TestEncoderMode::slowcreate:
      text += ":" + std::to_string(spec.first);
      break;
    case TestEncoderMode::block:
      text += ":" + std::to_string(spec.first) + ":" + std::to_string(spec.second);
      break;
    default:
      break;
  }
  if (spec.limit > 0) text += "x" + std::to_string(spec.limit);
  return text;
}

inline bool test_encoder_spec_active(const TestEncoderSpec& spec, int create_number) {
  return spec.mode != TestEncoderMode::ok && (spec.limit == 0 || create_number <= spec.limit);
}

namespace test_encoder_detail {

inline std::string trim(const std::string& text) {
  size_t begin = 0;
  size_t end = text.size();
  while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' || text[begin] == '\n')) ++begin;
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r' || text[end - 1] == '\n')) --end;
  return text.substr(begin, end - begin);
}

inline bool parse_uint(const std::string& text, int& out) {
  if (text.empty()) return false;
  long long value = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') return false;
    value = value * 10 + (c - '0');
    if (value > 1000000000LL) return false;
  }
  out = static_cast<int>(value);
  return true;
}

}  // namespace test_encoder_detail

inline TestEncoderSpec parse_test_encoder_spec(const std::string& list, const std::string& id) {
  std::string named;
  std::string star;
  bool have_named = false;
  bool have_star = false;
  size_t from = 0;
  while (from <= list.size()) {
    const size_t semi = list.find(';', from);
    const std::string item =
        test_encoder_detail::trim(list.substr(from, semi == std::string::npos ? std::string::npos : semi - from));
    if (!item.empty()) {
      const size_t equals = item.find('=');
      if (equals != std::string::npos) {
        const std::string entry_id = test_encoder_detail::trim(item.substr(0, equals));
        const std::string entry_mode = test_encoder_detail::trim(item.substr(equals + 1));
        if (entry_id == id) {
          named = entry_mode;
          have_named = true;
        } else if (entry_id == "*") {
          star = entry_mode;
          have_star = true;
        }
      }
    }
    if (semi == std::string::npos) break;
    from = semi + 1;
  }

  TestEncoderSpec spec;
  const std::string raw = have_named ? named : (have_star ? star : std::string("ok"));
  std::string mode_text = test_encoder_detail::trim(raw);
  int limit = 0;
  const size_t suffix = mode_text.find_last_of('x');
  if (suffix != std::string::npos) {
    int parsed_limit = 0;
    if (test_encoder_detail::parse_uint(mode_text.substr(suffix + 1), parsed_limit) && parsed_limit > 0) {
      limit = parsed_limit;
      mode_text = test_encoder_detail::trim(mode_text.substr(0, suffix));
    }
  }

  const auto unreadable = [&] {
    spec.mode = TestEncoderMode::ok;
    spec.first = 0;
    spec.second = 0;
    spec.limit = 0;
    spec.unreadable = true;
    return spec;
  };

  if (mode_text == "ok") {
    spec.mode = TestEncoderMode::ok;
  } else if (mode_text == "absent") {
    spec.mode = TestEncoderMode::absent;
  } else if (mode_text == "createfail") {
    spec.mode = TestEncoderMode::createfail;
  } else if (mode_text == "crash") {
    spec.mode = TestEncoderMode::crash;
  } else if (mode_text == "fault") {
    spec.mode = TestEncoderMode::fault;
  } else if (mode_text == "silent") {
    spec.mode = TestEncoderMode::silent;
  } else if (mode_text.rfind("max:", 0) == 0) {
    int width = 0;
    if (!test_encoder_detail::parse_uint(mode_text.substr(4), width)) return unreadable();
    spec.mode = TestEncoderMode::max;
    spec.first = width;
  } else if (mode_text.rfind("die:", 0) == 0) {
    int packet = 0;
    if (!test_encoder_detail::parse_uint(mode_text.substr(4), packet)) return unreadable();
    spec.mode = TestEncoderMode::die;
    spec.first = packet;
  } else if (mode_text.rfind("block:", 0) == 0) {
    const std::string rest = mode_text.substr(6);
    const size_t colon = rest.find(':');
    int frame = 0;
    int milliseconds = 0;
    if (colon == std::string::npos || !test_encoder_detail::parse_uint(rest.substr(0, colon), frame) ||
        !test_encoder_detail::parse_uint(rest.substr(colon + 1), milliseconds)) {
      return unreadable();
    }
    spec.mode = TestEncoderMode::block;
    spec.first = frame;
    spec.second = milliseconds;
  } else if (mode_text.rfind("slowcreate:", 0) == 0) {
    int milliseconds = 0;
    if (!test_encoder_detail::parse_uint(mode_text.substr(11), milliseconds)) return unreadable();
    spec.mode = TestEncoderMode::slowcreate;
    spec.first = milliseconds;
  } else {
    return unreadable();
  }
  spec.limit = limit;
  return spec;
}

// Registers fake encoders under the real AMF ids while BUFFRX_DATA_ROOT and BUFFRX_TEST_ENCODER are set.
// Once per obs_startup: obs_shutdown forgets every registered type.
void register_test_encoders();
// True once they are registered: the engine then takes the render card for an AMD one, so the texture encoders go first as on a real one.
bool test_encoders_active();

}  // namespace bx
