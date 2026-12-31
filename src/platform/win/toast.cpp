#include "../../engine/toast.h"
#include "../../engine/play_sound.h"

#include <d2d1.h>
#include <windowsx.h>
#include <dwrite.h>
#include <dwrite_3.h>
#include <mmsystem.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <utility>

#include "../../shared/files.h"
#include "../../shared/l10n.h"
#include "../../shared/log.h"
#include "../../engine/capture_enum.h"
#include "../../engine/gamepad.h"
#include "../../engine/ui/ui_icons.h"
#include "../../engine/ui/ui_script.h"

namespace bx {
namespace {

constexpr UINT kShowMessage = WM_APP + 41;
constexpr UINT kToggleMessage = WM_APP + 42;
constexpr UINT kBackMessage = WM_APP + 43;
constexpr UINT kPreviewFailed = WM_APP + 44;
constexpr UINT kPadMessage = WM_APP + 45;
constexpr UINT_PTR kReveal = 2, kSharePoll = 3, kRecapExpiry = 4, kFeedbackClear = 5;
constexpr UINT_PTR kFadeTimer = 1;
constexpr UINT kFadeStepMs = 8;  // a timer is a step at best: 8 ms with the finer clock held, so a fade runs near 100 Hz
constexpr uint32_t kFadeInMs = 160;
constexpr uint32_t kFadeOutMs = 140;
// The card in device-independent pixels; scaled by the monitor's DPI when drawn.
constexpr float kWidth = 340.0f;
constexpr float kHeight = 78.0f;
constexpr float kMargin = 16.0f;
constexpr float kHead = 66.0f;  // an open card's heading, its line and the space under it
constexpr float kRow = 48.0f;   // a row of the share step
constexpr float kLine = 15.5f;  // a line of small text

D2D1_COLOR_F color(uint32_t rgb, float alpha = 1.0f) {
  return D2D1::ColorF(static_cast<float>((rgb >> 16) & 0xff) / 255.0f, static_cast<float>((rgb >> 8) & 0xff) / 255.0f,
                      static_cast<float>(rgb & 0xff) / 255.0f, alpha);
}

template <typename T>
void release(T*& pointer) {
  if (pointer) {
    pointer->Release();
    pointer = nullptr;
  }
}

// Created once per process on first use and kept: both factories are cheap to hold and costly to make.
ID2D1Factory* d2d_factory() {
  static ID2D1Factory* factory = [] {
    ID2D1Factory* made = nullptr;
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), nullptr,
                                 reinterpret_cast<void**>(&made)))) {
      return static_cast<ID2D1Factory*>(nullptr);
    }
    return made;
  }();
  return factory;
}

IDWriteFactory* dwrite_factory() {
  static IDWriteFactory* factory = [] {
    IUnknown* made = nullptr;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), &made))) {
      return static_cast<IDWriteFactory*>(nullptr);
    }
    return static_cast<IDWriteFactory*>(made);
  }();
  return factory;
}

// JetBrains Mono from the runtime's own font files, as a private collection: nothing is installed in
// Windows. Built once; null (the card falls back to Consolas) when the files or DirectWrite 3 are missing.
IDWriteFontCollection* mono_collection(const std::string& font_dir) {
  static IDWriteFontCollection* collection = [&]() -> IDWriteFontCollection* {
    if (font_dir.empty()) return nullptr;
    IDWriteFactory5* factory = nullptr;
    if (!dwrite_factory() || FAILED(dwrite_factory()->QueryInterface(__uuidof(IDWriteFactory5), reinterpret_cast<void**>(&factory)))) {
      return nullptr;
    }
    IDWriteFontSetBuilder1* builder = nullptr;
    IDWriteFontCollection1* made = nullptr;
    if (SUCCEEDED(factory->CreateFontSetBuilder(&builder))) {
      for (const char* face : {"JetBrainsMonoNL-Medium.ttf", "JetBrainsMonoNL-Bold.ttf", "JetBrainsMonoNL-ExtraBold.ttf"}) {
        const std::string path = font_dir + fs::kSep + face;
        const std::wstring file_path = wide_path(path);
        IDWriteFontFile* file = nullptr;
        if (SUCCEEDED(factory->CreateFontFileReference(file_path.c_str(), nullptr, &file))) {
          builder->AddFontFile(file);
          file->Release();
        }
      }
      IDWriteFontSet* set = nullptr;
      if (SUCCEEDED(builder->CreateFontSet(&set))) {
        if (FAILED(factory->CreateFontCollectionFromFontSet(set, &made))) made = nullptr;
        set->Release();
      }
      builder->Release();
    }
    factory->Release();
    return made;
  }();
  return collection;
}

}  // namespace

// A fullscreen game, borderless included: a topmost window over one can take it out of independent
// flip, and the game then stutters in its own frames and in every clip of them. The old rule only
// looked for true exclusive fullscreen, so borderless games - most of them - got the mark and the
// toast, and the recording was choppy from the mark and the five seconds after a save from the card.
// The foreground check names borderless games too; the notification state still catches exclusive
// fullscreen when the foreground window cannot be read.
bool fullscreen_app_running() {
  ForegroundWindow foreground;
  if (foreground_window(foreground) && foreground.fullscreen) return true;
  QUERY_USER_NOTIFICATION_STATE state{};
  return SUCCEEDED(SHQueryUserNotificationState(&state)) &&
         (state == QUNS_RUNNING_D3D_FULL_SCREEN || state == QUNS_BUSY);
}

struct Toast::Card {
  ToastKind kind = ToastKind::success;
  std::string title;
  std::string detail;
  ToastChime chime = ToastChime::none;
  bool sound_enabled = false;
  bool show_over_fullscreen = false;
  bool panel_in_front = false;
  ToastColors colors;
  bool compact = false;
  bool capture_active = false;
  bool sound_while_capturing = true;
  bool cards_enabled = true;
  SoundBytes sound;
  int seconds = 5;
  NoticeData data;
  std::string key;
  RECT anchor{};
};

Toast::~Toast() { destroy(); }

bool Toast::create(const std::string& font_dir) {
  font_dir_ = font_dir;
  WNDCLASSEXW window_class{};
  window_class.cbSize = sizeof(window_class);
  window_class.lpfnWndProc = &Toast::window_proc;
  window_class.hInstance = GetModuleHandleW(nullptr);
  window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  window_class.lpszClassName = L"BuffrX.Toast";
  RegisterClassExW(&window_class);
  window_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"BuffrX.Toast",
                            L"BuffrX notification", WS_POPUP | WS_CLIPCHILDREN, 0, 0, 1, 1, nullptr, nullptr,
                            window_class.hInstance, this);
  if (!window_) return false;
  // The card is on the screen, not in the clip: Windows leaves it out of every capture, the display one
  // included. BUFFRX_MARK_VISIBLE=1 leaves it in, so a probe can see it. Window thread only (rec_mark.cpp).
  if (!getenv("BUFFRX_MARK_VISIBLE")) SetWindowDisplayAffinity(window_, WDA_EXCLUDEFROMCAPTURE);
  return true;
}

void Toast::set_sound_resolver(std::function<SoundBytes(ToastChime)> resolver) { sound_resolver_ = std::move(resolver); }

void Toast::destroy() {
  hide();
  if (window_) {
    MSG pending{};
    while (PeekMessageW(&pending, window_, kShowMessage, kShowMessage, PM_REMOVE))
      delete reinterpret_cast<Card*>(pending.lParam);
    DestroyWindow(window_);
    window_ = nullptr;
  }
}

void Toast::show(ToastKind kind, const std::string& title, const std::string& detail, ToastChime chime,
                 bool sound_enabled, const ToastColors& colors, bool show_over_fullscreen, bool panel_in_front, bool compact,
                 bool capture_active, bool sound_while_capturing, bool cards_enabled, int seconds, NoticeData data) {
  if (!window_) return;
  SoundBytes sound;
  if (chime != ToastChime::none && sound_resolver_) sound = sound_resolver_(chime);
  Card* card = new Card{kind, title, detail, chime, sound_enabled, show_over_fullscreen, panel_in_front, colors, compact,
                        capture_active, sound_while_capturing, cards_enabled, {}, 5, {}, {}, {}};
  card->sound = std::move(sound);
  card->seconds = notice_seconds(seconds);
  card->data = std::move(data);
  if (!PostMessageW(window_, kShowMessage, 0, reinterpret_cast<LPARAM>(card))) delete card;
}

LRESULT CALLBACK Toast::window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  Toast* self = nullptr;
  if (message == WM_NCCREATE) {
    self = static_cast<Toast*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
    SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
  } else {
    self = reinterpret_cast<Toast*>(GetWindowLongPtrW(window, GWLP_USERDATA));
  }
  if (self && self->window_ == window) return self->handle_message(message, wparam, lparam);
  return DefWindowProcW(window, message, wparam, lparam);
}

LRESULT Toast::handle_message(UINT message, WPARAM wparam, LPARAM lparam) {
  switch (message) {
    case kShowMessage:
      present(reinterpret_cast<Card*>(lparam));
      return 0;
    case kToggleMessage:
      if (active_ && active_->data.expandable() && !leaving_) {
        if (!active_->data.marker.empty()) undo_marker();
        else {
          if (!expanded_ && wparam) pad_active_ = true;
          expand(!expanded_);
        }
      }
      return 0;
    case kPreviewFailed:
      if (generation_ == wparam && preview_) {
        stop_picture();
        say("preview", tr("No preview for this one"), true);
        refresh();
      }
      return 0;
    case kPadMessage:
      handle_pad(static_cast<uint32_t>(wparam));
      return 0;
    case kBackMessage:
    case WM_CLOSE:
      if (expanded_) click("close");
      return 0;
    case WM_KEYDOWN:
      if (wparam == VK_ESCAPE && expanded_) click("close");
      return 0;
    case WM_MOUSEACTIVATE:
      return expanded_ ? MA_ACTIVATE : MA_NOACTIVATE;
    case WM_NCHITTEST:
      return expanded_ ? HTCLIENT : HTTRANSPARENT;
    case WM_SETCURSOR:
      if (expanded_ && LOWORD(lparam) == HTCLIENT) {
        POINT p{};
        if (GetCursorPos(&p) && ScreenToClient(window_, &p)) {
          for (const auto& button : buttons_) {
            if (PtInRect(&button.rect, p)) {
              SetCursor(LoadCursorW(nullptr, IDC_HAND));
              return TRUE;
            }
          }
        }
      }
      break;
    case WM_PAINT:
      if (expanded_) {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(window_, &ps);
        if (memory_dc_) BitBlt(dc, 0, 0, size_.cx, size_.cy, memory_dc_, 0, 0, SRCCOPY);
        EndPaint(window_, &ps);
        return 0;
      }
      break;
    case WM_MOUSELEAVE:
      if (!hovered_.empty()) {
        hovered_.clear();
        pressed_.clear();
        refresh(true);
      }
      return 0;
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP: {
      if (!expanded_) return 0;
      POINT p{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      std::string action;
      for (const auto& button : buttons_) if (PtInRect(&button.rect, p)) action = button.action;
      if (message == WM_MOUSEMOVE) {
        if (hovered_ == action && !pad_active_) return 0;
        pad_active_ = false;
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window_, 0};
        TrackMouseEvent(&track);
        hovered_ = action;
        refresh(true);
      } else if (message == WM_LBUTTONDOWN) {
        pad_active_ = false;
        pressed_ = action;
        if (!pressed_.empty()) refresh(true);
      } else {
        const auto pressed = std::exchange(pressed_, {});
        if (!action.empty() && pressed == action) click(action);
        else if (!pressed.empty()) refresh(true);
      }
      return 0;
    }
    case WM_TIMER: {
      if (wparam == kFeedbackClear) {
        KillTimer(window_, kFeedbackClear);
        if (expanded_ && !busy_ && !feedback_.empty()) {
          say("", "");
          refresh();
        }
        return 0;
      }
      if (wparam == kRecapExpiry && expanded_ && active_ && active_->data.recap() && !reviewing_) {
        click("close");
        return 0;
      }
      if (wparam == kReveal && expanded_) {
        const float t = std::min(1.f, (GetTickCount() - expand_at_) / 140.f);
        const int height = size_.cy - static_cast<int>((size_.cy - compact_height_) * std::pow(1.f - t, 3));
        SetWindowPos(window_, nullptr, 0, 0, size_.cx, height, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOZORDER);
        if (t >= 1) { KillTimer(window_, kReveal); set_fine_timer(false); }
        return 0;
      }
      if (wparam == kSharePoll) {
        KillTimer(window_, kSharePoll);
        if (!share_job_.empty() && expanded_) {
          Json args = Json::object();
          args.set("id", Json(share_job_));
          request("share.get", args);
        }
        return 0;
      }
      if (expanded_) return 0;
      if (wparam != kFadeTimer || !visible_) return 0;
      const uint32_t now = GetTickCount();
      if (!leaving_ && now - shown_at_ >= kFadeInMs + hold_ms_) {
        leaving_ = true;
        fade_out_at_ = now;
        set_fine_timer(true);
        SetTimer(window_, kFadeTimer, kFadeStepMs, nullptr);
      }
      if (leaving_) {
        const uint32_t elapsed = now - fade_out_at_;
        if (elapsed >= kFadeOutMs) {
          hide();
          return 0;
        }
        const float t = static_cast<float>(elapsed) / static_cast<float>(kFadeOutMs);
        const float eased = t * t * t;
        set_alpha(static_cast<BYTE>(std::lround(255.0f * (1.0f - eased))), static_cast<int>(std::lround(8.0f * eased)));
      } else {
        const uint32_t elapsed = now - shown_at_;
        if (elapsed >= kFadeInMs) {
          // Fully in: nothing changes until the fade-out, so the timer sleeps through the hold instead of redrawing at 60 Hz.
          set_alpha(255, 0);
          set_fine_timer(false);
          SetTimer(window_, kFadeTimer, std::max<uint32_t>(kFadeStepMs, kFadeInMs + hold_ms_ - elapsed), nullptr);
        } else {
          const float t = static_cast<float>(elapsed) / static_cast<float>(kFadeInMs);
          const float inv = 1.0f - t;
          const float eased = 1.0f - inv * inv * inv;
          set_alpha(static_cast<BYTE>(std::lround(255.0f * eased)), static_cast<int>(std::lround(12.0f * (1.0f - eased))));
        }
      }
      return 0;
    }
    default:
      break;
  }
  return DefWindowProcW(window_, message, wparam, lparam);
}

void Toast::present(Card* card) {
  if (!card) return;
  if (panel_front && panel_front() && (card->data.expandable() || card->data.recap())) {
    GetWindowRect(GetForegroundWindow(), &card->anchor);
    card->panel_in_front = false;
  }
  // A success or info card is not worth the game's frame pacing unless the person asked for them: over a
  // fullscreen game the chime, if the notice asked for one, is all the feedback - so it plays then even with
  // the sound setting off. A warning still draws: the user has to see it, and it is rare. The sound is the
  // notice's own request and nothing else's - a skipped card used to force one for every notice, so a
  // background notice over a game (a peak lowered, an encoder step) was an unexplained beep.
  const ToastCardDecision decision =
      toast_card_decision(card->kind, card->cards_enabled && fullscreen_app_running(), card->show_over_fullscreen,
                          card->panel_in_front, card->cards_enabled);
  const bool chimes = toast_chime_plays(decision, card->chime, card->sound_enabled, card->capture_active,
                                        card->sound_while_capturing);
  // What was decided, in the log: a notice that "did not show" used to leave nothing to read.
  const char* chime_note = chimes                                  ? "played"
                           : card->capture_active                  ? "silent (capturing)"
                           : toast_plays_sound(card->chime)        ? "silent (sound off)"
                                                                   : "none asked";
  BX_LOG_INFO("notice \"%s\": card=%s chime=%s", card->title.c_str(),
              decision == ToastCardDecision::draw             ? "drawn"
              : decision == ToastCardDecision::skip_fullscreen ? "skipped (fullscreen game)"
              : decision == ToastCardDecision::skip_hidden     ? "suppressed (cards hidden)"
                                                              : "suppressed (panel in front)",
              chime_note);
  if (chimes) {
    SoundBytes sound = card->sound;
    if (!sound) {
      SoundEvent event = SoundEvent::saved;
      if (sound_event_of(card->chime, event)) sound = set_sound("wood", event);
    }
    play_sound(sound);
  }
  if (decision != ToastCardDecision::draw) {
    delete card;
    return;
  }
  std::shared_ptr<Card> next(card);
  if (expanded_) {
    // Do not change the file or destination underneath an action.
    next->chime = ToastChime::none;
    if (!pending_ || !pending_->data.recap()) pending_ = next;
    return;
  }
  active_ = next;
  poster_.reset();
  ++generation_;
  if (card->data.expandable() && expand_key) card->key = display_shortcut(expand_key());
  hold_ms_ = card->seconds * 1000u;
  if (!render(*card)) { hide(); return; }
  if (card->data.recap()) { expand(true); return; }
  shown_at_ = GetTickCount();
  leaving_ = false;
  if (!visible_) {
    visible_ = true;
    set_alpha(0);
    ShowWindow(window_, SW_SHOWNOACTIVATE);
  }
  SetWindowPos(window_, HWND_TOPMOST, position_.x, position_.y, size_.cx, size_.cy,
               SWP_NOACTIVATE | SWP_SHOWWINDOW);
  set_fine_timer(true);
  SetTimer(window_, kFadeTimer, kFadeStepMs, nullptr);
  request_poster();
}

void Toast::set_fine_timer(bool on) {
  if (on == fine_timer_) return;
  fine_timer_ = on;
  if (on) timeBeginPeriod(1);
  else timeEndPeriod(1);
}

namespace {

// A still at the size it is drawn: averaged down, because Direct2D's own scaling of a large picture to a small box flickers
// along every edge. `cover` fills the box and cuts the rest; otherwise the whole picture fits inside it.
Toast::Poster scaled_picture(const Toast::Poster& from, int box_w, int box_h, bool cover) {
  Toast::Poster out;
  if (!from.valid() || box_w < 1 || box_h < 1) return out;
  const float fit_w = static_cast<float>(box_w) / from.width, fit_h = static_cast<float>(box_h) / from.height;
  const float fit = cover ? std::max(fit_w, fit_h) : std::min(fit_w, fit_h);
  out.width = std::clamp(static_cast<int>(std::lround(from.width * fit)), 1, box_w);
  out.height = std::clamp(static_cast<int>(std::lround(from.height * fit)), 1, box_h);
  out.pixels.resize(static_cast<size_t>(out.width) * out.height * 4);
  const float step = 1.0f / fit;
  const float left = (from.width - out.width * step) / 2, top = (from.height - out.height * step) / 2;
  for (int y = 0; y < out.height; ++y) {
    const int y0 = std::clamp(static_cast<int>(top + y * step), 0, from.height - 1);
    const int y1 = std::clamp(static_cast<int>(top + (y + 1) * step), y0 + 1, from.height);
    for (int x = 0; x < out.width; ++x) {
      const int x0 = std::clamp(static_cast<int>(left + x * step), 0, from.width - 1);
      const int x1 = std::clamp(static_cast<int>(left + (x + 1) * step), x0 + 1, from.width);
      uint32_t sum[3] = {};
      for (int sy = y0; sy < y1; ++sy) {
        const uint8_t* p = &from.pixels[(static_cast<size_t>(sy) * from.width + x0) * 4];
        for (int sx = x0; sx < x1; ++sx, p += 4) for (int c = 0; c < 3; ++c) sum[c] += p[c];
      }
      const uint32_t n = static_cast<uint32_t>((x1 - x0) * (y1 - y0));
      uint8_t* to = &out.pixels[(static_cast<size_t>(y) * out.width + x) * 4];
      for (int c = 0; c < 3; ++c) to[c] = static_cast<uint8_t>(sum[c] / n);
      to[3] = 255;
    }
  }
  return out;
}

std::string file_name(const std::string& path) { return path.substr(path.find_last_of("\\/") + 1); }

}  // namespace

bool Toast::render(const Card& card) {
  ID2D1Factory* factory = d2d_factory();
  IDWriteFactory* writer = dwrite_factory();
  if (!factory || !writer) return false;

  // The monitor being played on: where the foreground window is, else the primary one.
  HWND foreground = GetForegroundWindow();
  HMONITOR monitor = foreground ? MonitorFromWindow(foreground, MONITOR_DEFAULTTOPRIMARY)
                                : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO info{};
  info.cbSize = sizeof(info);
  if (!GetMonitorInfoW(monitor, &info)) return false;
  UINT dpi_x = 96;
  using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
  static const auto get_dpi = reinterpret_cast<GetDpiForMonitorFn>(
      reinterpret_cast<void*>(GetProcAddress(LoadLibraryW(L"shcore.dll"), "GetDpiForMonitor")));
  UINT dpi_y = 96;
  if (get_dpi) get_dpi(monitor, 0, &dpi_x, &dpi_y);
  const float scale = static_cast<float>(dpi_x) / 96.0f;

  // The interface's face; Consolas from Windows when the runtime's files could not be read.
  IDWriteFontCollection* mono = mono_collection(font_dir_);
  const wchar_t* family = mono ? L"JetBrains Mono NL" : L"Consolas";
  IDWriteTextFormat* title_format = nullptr;
  IDWriteTextFormat* detail_format = nullptr;
  IDWriteInlineObject* ellipsis = nullptr;
  bool ok = SUCCEEDED(writer->CreateTextFormat(family, mono, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                               DWRITE_FONT_STRETCH_NORMAL, 13.5f, L"en-us", &title_format)) &&
            SUCCEEDED(writer->CreateTextFormat(family, mono, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL,
                                               DWRITE_FONT_STRETCH_NORMAL, 11.5f, L"en-us", &detail_format));
  if (ok) {
    const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    if (SUCCEEDED(writer->CreateEllipsisTrimmingSign(detail_format, &ellipsis))) {
      title_format->SetTrimming(&trimming, ellipsis);
      detail_format->SetTrimming(&trimming, ellipsis);
    }
    title_format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    detail_format->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, kLine, 11.0f);
  }
  const std::string language = l10n::language();
  const bool rtl = l10n::active() && l10n::active()->language.rtl;
  const auto capitals = [&](const std::string& s) { return wide_path(ui::capitals(s, language)); };
  // The width a text takes on one line.
  const auto width_of = [&](const std::wstring& text, IDWriteTextFormat* format) {
    IDWriteTextLayout* layout = nullptr;
    DWRITE_TEXT_METRICS metrics{};
    if (SUCCEEDED(writer->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), format, 10000.0f, 100.0f, &layout))) layout->GetMetrics(&metrics);
    release(layout);
    return metrics.width;
  };
  // How many lines a sentence takes: a card is as tall as what it says, up to five lines.
  const auto lines_of = [&](const std::string& s, float width) {
    if (!ok || s.empty()) return 0;
    const auto text = capitals(s);
    IDWriteTextLayout* layout = nullptr;
    DWRITE_TEXT_METRICS metrics{};
    detail_format->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    if (SUCCEEDED(writer->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), detail_format, width, 1000.0f, &layout)))
      layout->GetMetrics(&metrics);
    release(layout);
    return std::clamp(static_cast<int>(metrics.lineCount), 1, 5);
  };

  const bool marker = !card.data.marker.empty();
  const bool recap = card.data.recap() && !reviewing_;
  const std::string key_text = display_shortcut(card.key);
  const bool hint = !expanded_ && !key_text.empty() && card.data.expandable();
  const float key_width = std::clamp(12.f + 7.f * key_text.size(), 30.f, 160.f);
  // A saved file shows its own picture, so the card says which moment was kept.
  const bool pictured = !expanded_ && !card.data.files.empty();
  const float text_x = pictured ? 124.f : 48.f;
  const int lines = pictured || expanded_ ? 1 : lines_of(tr_message(card.detail), 326.f - text_x);
  // What came of the last press stands in the control that was pressed; a long reason gets lines of its own.
  const bool at_control = feedback_for_ == "copy" || (sharing_ && (feedback_for_ == "link" || feedback_for_ == "send"));
  const int reason_lines = expanded_ && feedback_failed_ && !feedback_.empty() ? lines_of(feedback_, 290.f) : 0;
  const float reason_height = reason_lines ? 20.f + reason_lines * kLine : 0.f;
  const auto& hooks = channels_["webhooks"].items();
  const size_t strip = recap ? std::min<size_t>(kStrip, card.data.files.size()) : 0;
  const float strip_w = strip ? (312.f - 6.f * (strip - 1)) / strip : 0.f, strip_h = std::min(112.f, std::round(strip_w * 9.f / 16.f));
  const float pad_bar_height = expanded_ && pad_active_ ? 24.f : 0.f;
  const float card_width = kWidth;
  const float body = recap ? strip_h + 58.f : sharing_ ? (hooks.empty() ? 1 : 2) * kRow + 14.f : 234.f;
  const float card_height = expanded_ ? kHead + body + reason_height + pad_bar_height
                                      : std::max(kHeight, 46.f + lines * kLine + (hint && !pictured ? 22.f : 0.f));
  const int width = static_cast<int>(std::lround(card_width * scale));
  const int height = static_cast<int>(std::lround(card_height * scale));
  const int margin = static_cast<int>(std::lround(kMargin * scale));
  RECT area = info.rcWork;
  if (card.anchor.right > card.anchor.left && MonitorFromRect(&card.anchor, MONITOR_DEFAULTTONULL)) area = card.anchor;
  const POINT position{std::max(info.rcWork.left, area.right - width - margin),
                       std::max(info.rcWork.top, std::min(info.rcWork.bottom - height, area.top + margin))};
  std::string focused_action;
  if (expanded_ && pad_active_ && focus_index_ < buttons_.size()) {
    focused_action = buttons_[focus_index_].action;
  }
  buttons_.clear();

  // A card replacing one on screen: the old bitmap goes, the window keeps showing it until the new
  // one is pushed.
  if (memory_dc_) {
    SelectObject(memory_dc_, previous_bitmap_);
    DeleteObject(bitmap_);
    DeleteDC(memory_dc_);
    memory_dc_ = nullptr;
    bitmap_ = nullptr;
  }
  BITMAPINFO bitmap_info{};
  bitmap_info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bitmap_info.bmiHeader.biWidth = width;
  bitmap_info.bmiHeader.biHeight = -height;  // top-down
  bitmap_info.bmiHeader.biPlanes = 1;
  bitmap_info.bmiHeader.biBitCount = 32;
  bitmap_info.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  if (ok) {
    HDC screen = GetDC(nullptr);
    memory_dc_ = CreateCompatibleDC(screen);
    bitmap_ = CreateDIBSection(screen, &bitmap_info, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    ok = memory_dc_ && bitmap_;
  }
  ID2D1DCRenderTarget* target = nullptr;
  ID2D1SolidColorBrush* brush = nullptr;
  if (ok) {
    previous_bitmap_ = SelectObject(memory_dc_, bitmap_);
    std::memset(bits, 0, static_cast<size_t>(width) * height * 4);
    const D2D1_RENDER_TARGET_PROPERTIES properties = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f,
        96.0f);
    const RECT bounds{0, 0, width, height};
    ok = SUCCEEDED(factory->CreateDCRenderTarget(&properties, &target)) && SUCCEEDED(target->BindDC(memory_dc_, &bounds)) &&
         SUCCEEDED(target->CreateSolidColorBrush(color(card.colors.surface), &brush));
  }
  if (ok) {
    target->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale));
    const uint32_t tone = card.kind == ToastKind::warning ? card.colors.warn : card.colors.accent;
    target->BeginDraw();
    target->Clear(D2D1::ColorF(0, 0, 0, 0));
    const auto& c = card.colors;
    auto rect = [&](float x, float y, float w, float h) {
      return RECT{std::lround(x * scale), std::lround(y * scale), std::lround((x+w)*scale), std::lround((y+h)*scale)};
    };
    auto fill = [&](float x, float y, float w, float h, uint32_t rgb, float alpha = 1.f) {
      brush->SetColor(color(rgb, alpha));
      target->FillRectangle(D2D1::RectF(x,y,x+w,y+h), brush);
    };
    enum class Text { plain, bold, centre, centre_bold, wrapped };
    auto label = [&](const std::string& s, float x, float y, float w, float h, uint32_t rgb, Text style = Text::plain) {
      const auto text = capitals(s);
      const bool bold = style == Text::bold || style == Text::centre_bold;
      auto* font = bold ? title_format : detail_format;
      font->SetTextAlignment(style == Text::centre || style == Text::centre_bold ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_LEADING);
      font->SetParagraphAlignment(style == Text::wrapped ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      if (!bold) font->SetWordWrapping(style == Text::wrapped ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
      if (rtl) {
        font->SetReadingDirection(DWRITE_READING_DIRECTION_RIGHT_TO_LEFT);
        if (style == Text::plain || style == Text::bold) font->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);  // beside its sign, on the left
      }
      brush->SetColor(color(rgb));
      IDWriteTextLayout* layout = nullptr;
      if (FAILED(writer->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), font, w, h, &layout))) return;
      // A label a language makes longer than its place is set smaller before it is cut. A name of a file is only cut.
      if (style != Text::plain && style != Text::wrapped) {
        const float natural = width_of(text, font);
        if (natural > w) layout->SetFontSize(font->GetFontSize() * std::max(.75f, w / natural), {0, static_cast<UINT32>(text.size())});
      }
      target->DrawTextLayout({x, y}, layout, brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
      release(layout);
    };
    // The interface's own icons (ui_icons.h), stroked or filled, `size` units wide.
    auto icon = [&](const std::string& name, float x, float y, float size, uint32_t rgb, bool solid = false, float weight = 1.7f) {
      ID2D1PathGeometry* path = nullptr;
      ID2D1GeometrySink* sink = nullptr;
      const float k = size / 24.f;
      if (SUCCEEDED(factory->CreatePathGeometry(&path)) && SUCCEEDED(path->Open(&sink))) {
        bool open = false;
        const auto at = [&](float px, float py) { return D2D1::Point2F(x + px * k, y + py * k); };
        for (const auto& s : ui::parse_svg_path(ui::icon_path(name))) {
          if (s.kind == ui::PathSegment::move) {
            if (open) sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->BeginFigure(at(s.x, s.y), D2D1_FIGURE_BEGIN_FILLED);
            open = true;
          } else if (!open) continue;
          else if (s.kind == ui::PathSegment::line) sink->AddLine(at(s.x, s.y));
          else if (s.kind == ui::PathSegment::cubic) sink->AddBezier({at(s.c1x, s.c1y), at(s.c2x, s.c2y), at(s.x, s.y)});
          else { sink->EndFigure(D2D1_FIGURE_END_CLOSED); open = false; }
        }
        if (open) sink->EndFigure(D2D1_FIGURE_END_OPEN);
        brush->SetColor(color(rgb));
        if (SUCCEEDED(sink->Close())) {
          if (solid) target->FillGeometry(path, brush);
          target->DrawGeometry(path, brush, weight * std::max(1.f, k));
        }
      }
      release(sink);
      release(path);
    };
    // A still in its box, on whole device pixels. False while there is none.
    auto picture = [&](const std::shared_ptr<const Poster>& still, float x, float y, float w, float h, bool cover) {
      if (!still) return false;
      const RECT box = rect(x, y, w, h);
      const int box_w = box.right - box.left, box_h = box.bottom - box.top;
      const Poster shown = scaled_picture(*still, box_w, box_h, cover);
      ID2D1Bitmap* frame = nullptr;
      if (!shown.valid() ||
          FAILED(target->CreateBitmap(D2D1::SizeU(shown.width, shown.height), shown.pixels.data(), shown.width * 4,
                                      D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)), &frame)))
        return false;
      const float left = (box.left + (box_w - shown.width) / 2) / scale, top = (box.top + (box_h - shown.height) / 2) / scale;
      target->DrawBitmap(frame, D2D1::RectF(left, top, left + shown.width / scale, top + shown.height / scale));
      release(frame);
      return true;
    };
    const auto kind_icon = [](SaveKind kind) { return kind == SaveKind::shot ? "camera" : "film"; };
    const auto lit = [&](const std::string& id) { return hovered_ == id || (pad_active_ && focused_action == id); };
    auto button = [&](const std::string& id, const std::string& name, const std::string& text, float x, float y, float w, bool primary=false) {
      const bool enabled = !busy_;
      const bool hot = enabled && lit(id);
      if (enabled) buttons_.push_back({rect(x,y,w,34),id});
      fill(x,y,w,34,(primary && enabled) || hot ? tone : c.line);
      if (!primary || !enabled) fill(x+1,y+1,w-2,32,c.surface);
      if (hot) fill(x+1,y+1,w-2,32,primary ? c.on_accent : tone,pressed_ == id ? .24f : .12f);
      if (enabled && pad_active_ && focused_action == id) {
        brush->SetColor(color(primary ? c.ink : tone));
        target->DrawRectangle(D2D1::RectF(x+1.f,y+1.f,x+w-1.f,y+33.f),brush,2.f);
      }
      const uint32_t ink = !enabled ? c.muted : primary ? c.on_accent : c.ink;
      const float icon_w = name.empty() ? 0.f : 16.f;
      const float text_w = text.empty() ? 0.f : std::min(width_of(capitals(text), title_format) + 1.f, w - icon_w - (icon_w ? 25.f : 16.f));
      const float left = x + (w - text_w - icon_w - (icon_w && text_w ? 9.f : 0.f)) / 2;
      if (icon_w) icon(name, left, y + 9, 16, ink);
      if (!text.empty()) label(text, left + icon_w + (icon_w ? 9.f : 0.f), y, text_w, 34, ink, Text::centre_bold);
    };
    // The controls of the heading: 34 units square, an icon each, outlined under the pointer.
    auto small_button = [&](const std::string& id, const char* name, float x) {
      buttons_.push_back({rect(x,14,34,34),id});
      const bool hot = lit(id);
      if (hot) {
        fill(x,14,34,34,tone);
        fill(x+1,15,32,32,c.surface);
        fill(x+1,15,32,32,tone,.12f);
      }
      icon(name, x+8, 22, 18, hot ? tone : c.muted);
    };

    fill(0,0,card_width,card_height,expanded_ ? tone : c.line);
    const float border = expanded_ ? 2.f : 1.f;
    fill(border,border,card_width-2*border,card_height-2*border,c.surface);
    if (!expanded_) fill(0,0,3,card_height,tone);

    // What it is: the picture of what was saved, else a sign.
    const float mark_y = expanded_ ? 31.f : lines > 1 || (hint && !pictured) ? 29.f : card_height / 2;
    if (pictured) {
      fill(16,12,96,54,c.line);
      fill(17,13,94,52,c.surface);
      if (!picture(poster_,16,12,96,54,true)) icon(kind_icon(card.data.files.front().kind),54,29,20,c.muted);
    } else if (marker) {
      icon("bookmark",15,mark_y-10,20,tone);
    } else if (card.kind == ToastKind::warning) {
      icon("alert",14,mark_y-11,22,tone);
    } else {
      ID2D1PathGeometry* path = nullptr;
      ID2D1GeometrySink* sink = nullptr;
      if (SUCCEEDED(factory->CreatePathGeometry(&path)) && SUCCEEDED(path->Open(&sink))) {
        std::vector<D2D1_POINT_2F> points;
        for (const auto& p : ui::mark_outline()) points.push_back({14 + p.x * .07f, mark_y + (p.y - 215) * .07f});
        sink->BeginFigure(points.front(), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLines(points.data() + 1, static_cast<UINT32>(points.size() - 1));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        brush->SetColor(color(tone));
        if (SUCCEEDED(sink->Close())) target->FillGeometry(path, brush);
      }
      release(sink);
      release(path);
    }

    std::string title = tr_message(card.title), detail = tr_message(card.detail);
    uint32_t detail_color = c.muted;
    if (expanded_) {
      if (sharing_) title = card.data.files[index_].kind == SaveKind::shot ? tr("Share image") : tr("Share clip");
      if (sharing_) detail = file_name(card.data.files[index_].path);
      else if (reviewing_) detail = trf("{n} of {all}", {{"n", std::to_string(index_ + 1)}, {"all", std::to_string(card.data.files.size())}});
      else if (recap) detail = recap_counts(card.data);
      if (reviewing_ && !sharing_) title = card.data.game;
      if (!feedback_.empty() && !feedback_failed_ && !at_control) detail = feedback_, detail_color = tone;
    }
    const float title_y = expanded_ ? 11.f : detail.empty() && !hint ? card_height / 2 - 11 : pictured ? 11.f : lines > 1 || hint ? 13.f : card_height / 2 - 21;
    // The heading's own controls stand at its right end.
    const float controls = !expanded_ ? 0.f : reviewing_ && !sharing_ ? 3 : recap ? 1 : 2;
    const float right = expanded_ ? 326.f - controls * 37.f : 326.f;
    label(title,text_x,title_y,right-text_x,22,c.ink,Text::bold);
    if (lines > 1) label(detail,text_x,title_y+23,right-text_x,lines*kLine,detail_color,Text::wrapped);
    else label(detail,text_x,title_y+21,right-text_x,18,detail_color);
    if (hint) {
      const float y = pictured ? 49.f : title_y + 24.f + std::max(1, lines) * kLine;
      fill(text_x,y,key_width,18,tone);
      fill(text_x+1,y+1,key_width-2,16,c.surface);
      fill(text_x+1,y+1,key_width-2,16,tone,.10f);
      label(key_text,text_x,y,key_width,18,c.ink,Text::centre);
      label(marker ? tr("Undo") : tr("Open"),text_x+key_width+8,y,318.f-text_x-key_width,18,c.muted);
    }
    if (expanded_) {
      fill(14,kHead-9,312,1,c.line);
      if (sharing_) small_button("back","chevronLeft",252);
      else if (reviewing_) {
        small_button("prev","chevronLeft",215);
        small_button("next","chevronRight",252);
      } else if (!recap) small_button("collapse","chevronUp",252);
      small_button("close","close",289);
      if (recap) {
        // The last saves of the game, newest at the right; a press opens that one.
        const size_t first = card.data.files.size() - strip;
        for (size_t i = 0; i < strip; ++i) {
          const float x = 14.f + i * (strip_w + 6.f);
          const std::string id = "save" + std::to_string(first + i);
          buttons_.push_back({rect(x,kHead,strip_w,strip_h),id});
          const bool hot = lit(id);
          fill(x,kHead,strip_w,strip_h,c.line);
          fill(x+1,kHead+1,strip_w-2,strip_h-2,c.surface);
          if (!picture(strip_posters_[i],x,kHead,strip_w,strip_h,true))
            icon(kind_icon(card.data.files[first+i].kind),x+strip_w/2-10,kHead+strip_h/2-10,20,hot ? tone : c.muted);
          if (hot) {
            brush->SetColor(color(tone));
            target->DrawRectangle(D2D1::RectF(x+1,kHead+1,x+strip_w-1,kHead+strip_h-1),brush,2.f);
          }
        }
        button("review","",card.data.files.size() == 1 ? tr("Review") : tr("Review all"),14,kHead+strip_h+10,312,true);
      } else if (sharing_) {
        // The Share window's rows: a press does it, and the row's second line says how it went.
        auto row = [&](int at, const std::string& id, const char* name, const std::string& text, std::string line, const std::string& option,
                       const std::string& option_text, bool primary) {
          const float y = kHead + at * kRow, control = option.empty() ? 0.f : 62.f;
          const bool enabled = !busy_, hot = enabled && lit(id);
          if (enabled) buttons_.push_back({rect(14,y,312-control,kRow),id});
          fill(14,y,312,kRow,c.line);
          fill(15,y+(at ? 0.f : 1.f),310,kRow-(at ? 1.f : 2.f),c.surface);
          if (hot) fill(15,y+1,310-control,kRow-2,tone,pressed_ == id ? .22f : .12f);
          fill(24,y+10,28,28,primary ? tone : c.line);
          icon(name,30,y+16,16,primary ? c.on_accent : c.ink,std::string(name) == "discord",std::string(name) == "discord" ? .1f : 1.7f);
          uint32_t line_color = c.muted;
          if (feedback_for_ == id && !feedback_.empty() && !feedback_failed_) line = feedback_, line_color = tone;
          label(text,64,y+7,250-control,18,enabled ? c.ink : c.muted,Text::bold);
          label(line,64,y+25,250-control,16,line_color);
          if (hot && pad_active_) {
            brush->SetColor(color(tone));
            target->DrawRectangle(D2D1::RectF(15,y+1,325-control,y+kRow-1),brush,2.f);
          }
          if (option.empty()) return;
          const float ox = 326 - control + 4, oy = y + 10;
          const bool over = enabled && lit(option);
          if (enabled) buttons_.push_back({rect(ox,oy,50,28),option});
          fill(ox,oy,50,28,over ? tone : c.line);
          fill(ox+1,oy+1,48,26,c.surface);
          if (over) fill(ox+1,oy+1,48,26,tone,.12f);
          if (option_text.empty()) icon("chevronRight",ox+17,oy+6,16,c.ink);
          else label(option_text,ox,oy,50,28,c.ink,Text::centre);
        };
        row(0,"link","link",tr("Copy BuffrX link"),tr("For friends with BuffrX"),"minutes",trf("{n} h", {{"n", std::to_string(minutes_/60)}}),true);
        if (destination_ < hooks.size()) {
          const auto& hook = hooks[destination_];
          const std::string name = hook["name"].as_string();
          row(1,"send","discord",tr("Post to Discord"),name.empty() ? hook["hint"].as_string() : name,hooks.size() > 1 ? "destination" : "","",false);
        }
      } else if (index_ < card.data.files.size()) {
        const auto& item = card.data.files[index_];
        const float top = kHead;
        picture_rect_=rect(14,top,312,176);
        fill(14,top,312,176,c.line);
        fill(15,top+1,310,174,c.surface);
        if (!preview_) {
          buttons_.push_back({picture_rect_,"play"});
          const bool hot = lit("play");
          const bool ready = picture(poster_,15,top+1,310,174,false);
          const float cy = top + 88;
          if (item.kind == SaveKind::shot) {
            if (!ready) icon("camera",158,cy-12,24,hot ? tone : c.muted);
          } else {
            const float r = pressed_ == "play" ? 20.f : hot ? 24.f : 22.f;
            if (ready) {
              fill(15,top+1,310,174,0x000000,hot ? .04f : .18f);
              brush->SetColor(color(0x000000,.40f));
              target->FillEllipse(D2D1::Ellipse({170,cy},r+3,r+3),brush);
            }
            brush->SetColor(color(tone));
            target->FillEllipse(D2D1::Ellipse({170,cy},r,r),brush);
            icon("play",159,cy-11,22,c.on_accent,true,.6f);
          }
          if (hot) {
            brush->SetColor(color(tone));
            target->DrawRectangle(D2D1::RectF(15.f,top+1.f,325.f,top+175.f),brush,2.f);
          }
        } else label(tr("Opening preview\xE2\x80\xA6"),14,top,312,176,c.muted,Text::centre);
        const float row=top+186;
        const bool starred = favorite && favorite(item.path,false);
        button("favorite","","",14,row,34);
        icon("star",22,row+8,18,busy_ ? c.muted : starred || lit("favorite") ? tone : c.ink,starred);
        const bool copied = feedback_for_ == "copy" && !feedback_.empty() && !feedback_failed_;
        button("copy",copied ? "check" : "copy",copied ? feedback_ : tr("Copy"),58,row,126);
        button("share","share",tr("Share"),194,row,132,true);
      }
      if (reason_lines) {
        const float y = card_height - pad_bar_height - reason_height - 2.f;
        fill(14,y,312,reason_height-10,c.line);
        fill(15,y+1,310,reason_height-12,c.surface);
        fill(14,y,3,reason_height-10,c.warn);
        label(feedback_,26,y+5,290,reason_lines*kLine,c.ink,Text::wrapped);
      }
      if (pad_active_) {
        const float py = card_height - pad_bar_height;
        fill(2,py,card_width-4,1,c.line);
        const std::string prompt = preview_ ? tr("A PAUSE  LT/RT SEEK  X STAR  B BACK")
                                 : recap    ? tr("A OPEN  B CLOSE")
                                 : sharing_ ? tr("A SELECT  B BACK")
                                            : tr("A OPEN  X STAR  Y SHARE  B CLOSE");
        label(prompt,10,py+2,card_width-20,pad_bar_height-4,c.muted,Text::centre);
      }
    }
    ok = SUCCEEDED(target->EndDraw());
  }
  release(ellipsis);
  release(detail_format);
  release(title_format);
  release(brush);
  release(target);
  if (!ok) return false;
  position_ = position;
  size_ = SIZE{width, height};
  return true;
}

#ifdef BUFFRX_TEST_HOOKS
// Render to the normal offscreen DIB. No visible window, input injection, media files or network.
bool Toast::test_controls() {
  Toast view;
  Card card{};
  card.colors = toast_colors("clutch");
  card.title = "Clip saved";
  card.key = "Alt+C";
  card.data.add("test.mp4", SaveKind::clip);
  auto controls = [&](std::set<std::string> expected) {
    if (!view.render(card)) return false;
    for (const auto& button : view.buttons_) {
      if (!expected.erase(button.action) || button.rect.left < 0 || button.rect.top < 0 ||
          button.rect.right > view.size_.cx || button.rect.bottom > view.size_.cy) return false;
      for (const auto& other : view.buttons_) {
        RECT overlap;
        if (&button != &other && IntersectRect(&overlap, &button.rect, &other.rect)) return false;
      }
    }
    return expected.empty();
  };
  if (!controls({})) return false;
  view.expanded_ = true;
  if (!controls({"close","collapse","play","favorite","copy","share"})) return false;
  for (const auto& button : view.buttons_) {
    if (button.action == "favorite" && button.rect.right-button.rect.left > button.rect.bottom-button.rect.top+1) return false;
  }
  view.favorite = [](const std::string&, bool) { return true; };
  if (!controls({"close","collapse","play","favorite","copy","share"})) return false;
  auto still = std::make_shared<Poster>();
  still->width = 2;
  still->height = 4;
  still->pixels.assign(32, 255);
  view.poster_ = still;
  card.data.files.front().kind = SaveKind::shot;
  if (!controls({"close","collapse","play","favorite","copy","share"})) return false;
  const RECT area = view.picture_rect_;
  const LONG y = (area.top + area.bottom) / 2;
  if (GetPixel(view.memory_dc_, (area.left + area.right) / 2, y) != RGB(255,255,255) ||
      GetPixel(view.memory_dc_, area.left + 8, y) == RGB(255,255,255)) return false;
  card.data.files.front().kind = SaveKind::clip;
  view.hovered_ = "play";
  if (!controls({"close","collapse","play","favorite","copy","share"})) return false;
  view.hovered_.clear();
  view.poster_.reset();
  PosterReady deliver;
  view.load_poster = [&](const std::string&, PosterReady ready) { deliver = std::move(ready); };
  view.active_ = std::make_shared<Card>(card);
  view.active_->data.add("next.mp4", SaveKind::clip);
  view.expanded_ = true;
  view.request_poster();
  if (!deliver) return false;
  view.index_ = 1;
  deliver(still);
  if (view.poster_) return false;
  view.index_ = 0;
  ++view.generation_;
  deliver(still);
  if (view.poster_) return false;
  view.active_.reset();
  card.key = "Ctrl+Alt+Shift+F12";
  view.expanded_ = false;
  if (!controls({})) return false;
  view.expanded_ = true;
  view.sharing_ = true;
  if (!controls({"close","back","minutes","link"})) return false;
  Json::parse(R"({"webhooks":[{"id":"1","name":"One"},{"id":"2","name":"Two"}]})", view.channels_, card.detail);
  if (!controls({"close","back","minutes","link","send","destination"})) return false;
  const LONG usual = view.size_.cy;
  view.say("send", "The server did not take the file. It is over the limit of this channel, so make it shorter.", true);
  if (!controls({"close","back","minutes","link","send","destination"}) || view.size_.cy <= usual) return false;
  view.say("", "");
  view.sharing_ = false;
  card.data.game = "Example";
  if (!controls({"close","review","save0"})) return false;
  for (const char* name : {"b.png", "c.mp4", "d.mp4"}) card.data.add(name, SaveKind::clip);
  if (!controls({"close","review","save1","save2","save3"})) return false;
  view.reviewing_ = true;
  if (!controls({"close","prev","next","play","favorite","copy","share"})) return false;
  view.reviewing_ = view.expanded_ = false;
  card.data = {};
  card.data.marker = "id";
  card.data.session = "session";
  return controls({});  // a marker's key undoes it: nothing to press
}
#endif

void Toast::set_alpha(BYTE alpha, int dx) {
  if (!memory_dc_) return;
  POINT pos{position_.x + dx, position_.y};
  POINT origin{0, 0};
  BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
  HDC screen = GetDC(nullptr);
  UpdateLayeredWindow(window_, screen, &pos, &size_, memory_dc_, &origin, 0, &blend, ULW_ALPHA);
  ReleaseDC(nullptr, screen);
}

void Toast::toggle(bool from_pad) {
  if (window_) PostMessageW(window_, kToggleMessage, from_pad ? 1 : 0, 0);
}
void Toast::back() { if (window_) PostMessageW(window_, kBackMessage, 0, 0); }
void Toast::preview_failed() { if (window_) PostMessageW(window_, kPreviewFailed, generation_, 0); }
void Toast::pad_input(uint32_t pressed) {
  if (window_ && pressed) PostMessageW(window_, kPadMessage, static_cast<WPARAM>(pressed), 0);
}

void Toast::reset_pad_focus() {
  focus_index_ = 0;
  for (size_t i = 0; i < buttons_.size(); ++i) {
    const std::string& action = buttons_[i].action;
    if (action == "play" || action == "review" || action == "link") {
      focus_index_ = i;
      return;
    }
  }
}

void Toast::handle_pad(uint32_t pressed) {
  if (!expanded_ || !active_ || !pressed) return;
  const bool was_pad = pad_active_;
  pad_active_ = true;
  KillTimer(window_, kRecapExpiry);
  if (!was_pad) reset_pad_focus();
  auto has_action = [&](const char* name) {
    for (const auto& btn : buttons_) if (btn.action == name) return true;
    return false;
  };
  if (preview_) {
    if (pressed & pad_a) { if (picture_control) picture_control("toggle"); }
    else if (pressed & pad_lt) { if (picture_control) picture_control("seek-back"); }
    else if (pressed & pad_rt) { if (picture_control) picture_control("seek-forward"); }
    else if (pressed & pad_x) { click("favorite"); }
    else if (pressed & pad_y) { click("share"); }
    else if ((pressed & pad_lb) && has_action("prev")) { click("prev"); }
    else if ((pressed & pad_rb) && has_action("next")) { click("next"); }
    else if (pressed & pad_b) {
      stop_picture();
      refresh();
      reset_pad_focus();
      refresh(true);
    }
    return;
  }
  if (pressed & pad_b) {
    if (sharing_) click("back");
    else if (active_->data.expandable()) click("collapse");
    else click("close");
    return;
  }
  if ((pressed & pad_x) && has_action("favorite")) { click("favorite"); return; }
  if ((pressed & pad_y) && has_action("share")) { click("share"); return; }
  if ((pressed & pad_lb) && has_action("prev")) { click("prev"); return; }
  if ((pressed & pad_rb) && has_action("next")) { click("next"); return; }
  if (buttons_.empty()) {
    refresh();
    return;
  }
  if (focus_index_ >= buttons_.size()) reset_pad_focus();
  if (pressed & (pad_left | pad_up)) {
    focus_index_ = (focus_index_ + buttons_.size() - 1) % buttons_.size();
    refresh(was_pad);
    return;
  }
  if (pressed & (pad_right | pad_down)) {
    focus_index_ = (focus_index_ + 1) % buttons_.size();
    refresh(was_pad);
    return;
  }
  if (pressed & pad_a) {
    const std::string action = buttons_[focus_index_].action;
    click(action);
    return;
  }
  if (!was_pad) refresh();
}

void Toast::stop_picture() {
  if (preview_ && picture) picture(nullptr, RECT{}, {});
  preview_ = false;
}

void Toast::request_poster() {
  poster_.reset();
  for (auto& still : strip_posters_) still.reset();
  if (!load_poster || !active_ || active_->data.files.empty()) return;
  const auto& files = active_->data.files;
  if (active_->data.recap() && !reviewing_) {
    const size_t count = std::min<size_t>(kStrip, files.size()), first = files.size() - count;
    for (size_t i = 0; i < count; ++i)
      load_poster(files[first + i].path, [this, token = generation_, i](auto still) {
        if (token != generation_ || !active_ || !expanded_ || reviewing_) return;
        strip_posters_[i] = std::move(still);
        refresh(true);
      });
    return;
  }
  if (index_ >= files.size()) return;
  load_poster(files[index_].path, [this, token = generation_, item = index_](auto still) {
    if (token != generation_ || item != index_ || !active_) return;
    poster_ = std::move(still);
    if (expanded_) {
      if (!preview_ && !sharing_) refresh(true);
    } else if (visible_ && !leaving_ && render(*active_) && GetTickCount() - shown_at_ >= kFadeInMs) {
      set_alpha(255, 0);  // while it fades in, the next step shows it
    }
  });
}

void Toast::refresh(bool repaint_only) {
  if (!window_ || !active_ || !expanded_) return;
  if (!render(*active_)) { hide(); return; }
  // The reveal timer owns the height while a first frame or hover arrives.
  if (!repaint_only) SetWindowPos(window_, HWND_TOPMOST, position_.x, position_.y, size_.cx, size_.cy, SWP_NOACTIVATE);
  InvalidateRect(window_, nullptr, FALSE);
}

void Toast::expand(bool open) {
  if (!active_ || open == expanded_) return;
  if (!open) {
    if (active_->data.recap()) return;
    auto copy = pending_ ? std::move(*pending_) : *active_;
    copy.chime = ToastChime::none;
    hide();
    present(new Card(std::move(copy)));
    return;
  }
  KillTimer(window_, kFadeTimer);
  compact_height_ = size_.cy;
  previous_focus_ = GetForegroundWindow();
  expanded_ = visible_ = true;
  expanded_atomic_.store(true, std::memory_order_relaxed);
  if (on_expanded_change) on_expanded_change(true);
  leaving_ = false;
  SetWindowLongPtrW(window_, GWL_EXSTYLE, WS_EX_TOOLWINDOW | WS_EX_TOPMOST);
  if (!render(*active_)) { hide(); return; }
  reset_pad_focus();
  if (pad_active_) render(*active_);
  BOOL motion = TRUE;
  SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &motion, 0);
  const bool animate = motion && !active_->data.recap();
  SetWindowPos(window_, HWND_TOPMOST, position_.x, position_.y, size_.cx, animate ? compact_height_ : size_.cy,
               SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOACTIVATE);
  InvalidateRect(window_, nullptr, FALSE);
  if (animate) {
    expand_at_ = GetTickCount();
    set_fine_timer(true);
    SetTimer(window_, kReveal, kFadeStepMs, nullptr);
  } else set_fine_timer(false);
  if (!active_->data.recap()) SetForegroundWindow(window_);
  if (active_->data.recap()) SetTimer(window_, kRecapExpiry, hold_ms_, nullptr);
  request_poster();
}

void Toast::click(const std::string& action) {
  if (!active_ || !expanded_) return;
  KillTimer(window_, kRecapExpiry);
  if (action == "close") {
    auto next = std::move(pending_);
    hide();
    if (next) present(new Card(std::move(*next)));
    return;
  }
  if (busy_) return;
  if (action == "collapse") { expand(false); return; }
  say("", "");
  auto& data = active_->data;
  if (data.files.empty()) return;
  const std::string file = data.files[index_].path;
  if (action == "play") {
    preview_ = true;
    refresh();
    if (picture && active_) picture(window_, picture_rect_, file);
    return;
  }
  if (action == "favorite" && favorite) {
    favorite(file,true);
  } else if (action == "review" || action.starts_with("save")) {
    reviewing_ = true;
    index_ = action == "review" ? 0 : static_cast<size_t>(std::atoi(action.c_str() + 4));
    request_poster();
  } else if (action == "prev" || action == "next") {
    stop_picture();
    index_ = (index_ + (action == "prev" ? data.files.size()-1 : 1)) % data.files.size();
    request_poster();
  } else if (action == "back") sharing_ = false;
  else if (action == "minutes") minutes_ = minutes_==60 ? 240 : minutes_==240 ? 720 : minutes_==720 ? 1440 : 60;
  else if (action == "destination" && !channels_["webhooks"].items().empty())
    destination_ = (destination_+1) % channels_["webhooks"].items().size();
  else {
    Json args = Json::object();
    args.set("file", Json(file));
    if (action == "share") {
      stop_picture();
      sharing_=true;
      destination_=0;
      request("share.webhook.get", Json::object());
    } else if (action == "link") {
      args.set("minutes", Json(minutes_));
      request("link.share",args);
    } else if (action == "send") {
      args.set("fit", Json(true));
      request("share.prepare",args);
    }
    else if (action == "copy") request("clips.copy",args);
    return;
  }
  refresh();
  if (pad_active_ && (action == "review" || action == "back" || action.starts_with("save"))) {
    reset_pad_focus();
    refresh(true);
  }
}

// One press takes the marker back: nothing opens and the game keeps the focus.
void Toast::undo_marker() {
  if (!command) return;
  Card told = *active_;
  hide();
  Json args = Json::object();
  args.set("session", Json(told.data.session));
  args.set("marker_id", Json(told.data.marker));
  told.data = {};
  told.key.clear();
  told.chime = ToastChime::none;
  command("markers.remove", args, [this, told = std::move(told)](bool ok, const Json&, const std::string& error) mutable {
    told.kind = ok ? ToastKind::success : ToastKind::warning;
    told.title = ok ? N_("Marker removed") : N_("The marker is still there");
    told.detail = ok ? "" : error;
    present(new Card(std::move(told)));
  });
}

void Toast::request(std::string name, Json args) {
  if (!command) return;
  busy_ = true;
  if (name == "link.share") say("link", tr("Making the link\xE2\x80\xA6"));
  else if (name == "share.prepare") say("send", tr("Getting it ready\xE2\x80\xA6"));
  if (name != "share.get") refresh();
  command(name, std::move(args), [this,name,token=generation_](bool ok,const Json& result,const std::string& error) {
    if (token!=generation_ || !active_ || !expanded_) return;
    busy_=false;
    const std::string place = name=="clips.copy" ? "copy" : name.starts_with("link.") ? "link" : name=="share.webhook.get" ? "" : "send";
    const std::string percent = std::to_string(static_cast<int>(result["progress"].as_double()*100));
    Json next=Json::object();
    next.set("id",result["id"]);
    if (!ok) say(place, error.empty() ? tr("That did not work") : error, true);
    else if (name=="clips.copy") { say(place,tr("Copied")); SetTimer(window_, kFeedbackClear, 3000, nullptr); }
    else if (name=="link.share") { request("link.copy",next); return; }
    else if (name=="link.copy") { say(place,tr("Link copied")); SetTimer(window_, kFeedbackClear, 3000, nullptr); }
    else if (name=="share.webhook.get") channels_=result;
    else if (name=="share.prepare" || (name=="share.get" && preparing_post_)) {
      preparing_post_ = result["state"].as_string()=="fitting";
      if (preparing_post_) {
        share_job_=result["id"].as_string();
        busy_=true;
        say(place,trf("Shrinking {n}%", {{"n", percent}}));
        SetTimer(window_,kSharePoll,500,nullptr);
        refresh();
        return;
      }
      const auto& hooks=channels_["webhooks"].items();
      if (destination_<hooks.size() && result["state"].as_string()=="ready") {
        next.set("webhook_id",hooks[destination_]["id"]);
        request("share.discord",next);
        return;
      }
      say(place, result["error"].as_string(N_("The file is not ready to post")), true);
    } else if (result["state"].as_string()=="posting") {
      share_job_=result["id"].as_string();
      busy_=true;
      say(place, result["progress"].as_double() >= 1.0 ? tr("Waiting for Discord") : trf("Uploading {n}%", {{"n", percent}}));
      SetTimer(window_,kSharePoll,500,nullptr);
    } else if (result["state"].as_string()=="posted") say(place, tr("Posted"));
    else say(place, result["error"].as_string(N_("It was not posted")), true);
    refresh();
  });
}

void Toast::say(std::string place, std::string text, bool failed) {
  feedback_for_ = std::move(place);
  feedback_ = tr_message(text);
  feedback_failed_ = failed;
}

void Toast::disable() { if (visible_) hide(); }

void Toast::hide() {
  ++generation_;
  stop_picture();
  const bool return_focus = expanded_ && window_ && GetForegroundWindow() == window_;
  active_.reset();
  pending_.reset();
  buttons_.clear();
  pressed_.clear();
  hovered_.clear();
  poster_.reset();
  for (auto& still : strip_posters_) still.reset();
  say("", "");
  share_job_.clear();
  channels_ = Json();
  index_ = destination_ = 0;
  const bool was_expanded = expanded_;
  preparing_post_ = busy_ = reviewing_ = sharing_ = expanded_ = false;
  pad_active_ = false;
  focus_index_ = 0;
  expanded_atomic_.store(false, std::memory_order_relaxed);
  if (was_expanded && on_expanded_change) on_expanded_change(false);
  if (window_) {
    KillTimer(window_, kReveal);
    KillTimer(window_, kSharePoll);
    KillTimer(window_, kRecapExpiry);
    KillTimer(window_, kFeedbackClear);
    KillTimer(window_, kFadeTimer);
    set_fine_timer(false);
    if (visible_) ShowWindow(window_, SW_HIDE);
    SetWindowLongPtrW(window_, GWL_EXSTYLE, WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT);
    if (return_focus && previous_focus_ && IsWindow(previous_focus_)) SetForegroundWindow(previous_focus_);
  }
  visible_ = false;
  leaving_ = false;
  // Nothing of the card outlives it: the bitmap and its DC go with the window.
  if (memory_dc_) {
    SelectObject(memory_dc_, previous_bitmap_);
    DeleteObject(bitmap_);
    DeleteDC(memory_dc_);
    memory_dc_ = nullptr;
    bitmap_ = nullptr;
  }
}

}  // namespace bx
