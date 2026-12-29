#include "toast.h"

#include <d2d1.h>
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

#include "../shared/files.h"
#include "../shared/log.h"
#include "../shared/i18n.h"
#include "capture_enum.h"
#include "themes.h"

namespace bx {
namespace {

constexpr UINT kShowMessage = WM_APP + 41;
constexpr UINT_PTR kFadeTimer = 1;
constexpr UINT kFadeStepMs = 8;  // a timer is a step at best: 8 ms with the finer clock held, so a fade runs near 100 Hz
constexpr uint32_t kFadeInMs = 160;
constexpr uint32_t kHoldMs = 3400;       // a warning: long enough to read twice
constexpr uint32_t kHoldMsQuiet = 1900;  // a done or info card: read once, out of the way
constexpr uint32_t kHoldMsUpdate = 6000;  // a new version: long enough to click
constexpr uint32_t kFadeOutMs = 260;
// The card in device-independent pixels; scaled by the monitor's DPI when drawn.
constexpr float kWidth = 340.0f;
constexpr float kHeight = 96.0f;  // tag, title, two lines of detail, 16 px of air top and bottom
constexpr float kMargin = 16.0f;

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
        const std::string path = font_dir + "\\" + face;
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

constexpr uint64_t kMaxCustomSoundBytes = 4ull * 1024ull * 1024ull;

std::string sounds_path(const std::string& data_root, const std::string& leaf) {
  std::string base = data_root;
  if (!base.empty() && (base.back() == '\\' || base.back() == '/')) base.pop_back();
  return base.empty() ? "sounds\\" + leaf : base + "\\sounds\\" + leaf;
}

bool file_stamp(const std::wstring& path, uint64_t& size, uint64_t& mtime) {
  WIN32_FILE_ATTRIBUTE_DATA data{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) return false;
  if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
  size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
  mtime = (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime;
  return true;
}

struct CustomSoundEntry {
  uint64_t size = 0;
  uint64_t mtime = 0;
  bool ok = false;
  SoundBytes bytes;
};

std::mutex g_custom_sound_mutex;
std::map<std::string, CustomSoundEntry> g_custom_sound_cache;
std::set<std::string> g_custom_sound_warned;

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
};

ToastColors toast_colors(const std::string& theme) {
  const ThemeColors& t = theme_colors(theme);
  ToastColors colors;
  colors.accent = t.acc;
  colors.on_accent = t.on;
  colors.surface = t.tile;
  colors.line = t.line;
  colors.ink = t.fg;
  colors.muted = t.muted;
  colors.warn = t.warn;
  return colors;
}

bool sound_event_of(ToastChime chime, SoundEvent& out) {
  switch (chime) {
    case ToastChime::saved: out = SoundEvent::saved; return true;
    case ToastChime::quick: out = SoundEvent::quick; return true;
    case ToastChime::shot: out = SoundEvent::shot; return true;
    case ToastChime::started: out = SoundEvent::started; return true;
    case ToastChime::stopped: out = SoundEvent::stopped; return true;
    case ToastChime::alert: out = SoundEvent::alert; return true;
    case ToastChime::none: break;
  }
  return false;
}

const std::vector<uint8_t>& toast_chime_wav(ToastChime chime) {
  static const std::vector<uint8_t> silent;
  switch (chime) {
    case ToastChime::saved: { static const std::vector<uint8_t> wav = sound_render_wav("air_classic", SoundEvent::saved); return wav; }
    case ToastChime::quick: { static const std::vector<uint8_t> wav = sound_render_wav("air_classic", SoundEvent::quick); return wav; }
    case ToastChime::shot: { static const std::vector<uint8_t> wav = sound_render_wav("air_classic", SoundEvent::shot); return wav; }
    case ToastChime::started: { static const std::vector<uint8_t> wav = sound_render_wav("air_classic", SoundEvent::started); return wav; }
    case ToastChime::stopped: { static const std::vector<uint8_t> wav = sound_render_wav("air_classic", SoundEvent::stopped); return wav; }
    case ToastChime::alert: { static const std::vector<uint8_t> wav = sound_render_wav("air_classic", SoundEvent::alert); return wav; }
    case ToastChime::none: break;
  }
  return silent;
}

SoundBytes set_sound(const std::string& set, SoundEvent event) {
  static std::mutex mutex;
  static std::map<std::pair<std::string, int>, SoundBytes> cache;
  const std::string id = sound_set_or_default(set);
  const auto key = std::make_pair(id, static_cast<int>(event));
  std::lock_guard<std::mutex> lock(mutex);
  const auto found = cache.find(key);
  if (found != cache.end()) return found->second;
  SoundBytes bytes = std::make_shared<std::vector<uint8_t>>(sound_render_wav(id, event));
  cache.emplace(key, bytes);
  return bytes;
}

SoundBytes notice_sound(SoundEvent event, const std::string& set, const std::string& custom_leaf,
                        const std::string& data_root) {
  if (custom_leaf.empty() || !sound_leaf_valid(custom_leaf)) return set_sound(set, event);
  const std::string path = sounds_path(data_root, custom_leaf);
  const std::wstring wide = wide_path(path);
  uint64_t size = 0;
  uint64_t mtime = 0;
  const bool exists = file_stamp(wide, size, mtime);
  bool warn = false;
  {
    std::lock_guard<std::mutex> lock(g_custom_sound_mutex);
    const auto found = g_custom_sound_cache.find(path);
    if (exists && found != g_custom_sound_cache.end() && found->second.size == size && found->second.mtime == mtime) {
      if (found->second.ok) return found->second.bytes;
      warn = g_custom_sound_warned.insert(custom_leaf).second;
    } else {
      bool ok = false;
      SoundBytes bytes;
      if (exists && size > 0 && size <= kMaxCustomSoundBytes) {
        FILE* file = _wfopen(wide.c_str(), L"rb");
        if (file) {
          std::vector<uint8_t> data(static_cast<size_t>(size));
          const size_t read = std::fread(data.data(), 1, data.size(), file);
          const bool closed = std::fclose(file) == 0;
          if (read == data.size() && closed && wav_playable(data.data(), data.size())) {
            bytes = std::make_shared<std::vector<uint8_t>>(std::move(data));
            ok = true;
          }
        }
      }
      g_custom_sound_cache[path] = CustomSoundEntry{exists ? size : 0, exists ? mtime : 0, ok, bytes};
      if (ok) return bytes;
      warn = g_custom_sound_warned.insert(custom_leaf).second;
    }
  }
  if (warn) BX_LOG_WARN("notice sound: custom file %s is not playable, using the set's sound", custom_leaf.c_str());
  return set_sound(set, event);
}

namespace {
std::atomic<uint64_t> g_own_sound_start{0};
std::atomic<uint64_t> g_own_sound_end{0};
}  // namespace

std::pair<uint64_t, uint64_t> own_sound_window() { return {g_own_sound_start.load(), g_own_sound_end.load()}; }

void play_sound(const SoundBytes& wav) {
  if (!wav || wav->empty()) return;
  // A WAV header names its own byte rate at offset 28; anything unreadable counts as two seconds.
  uint32_t byte_rate = 0;
  if (wav->size() > 44) std::memcpy(&byte_rate, wav->data() + 28, sizeof(byte_rate));
  const uint64_t length_ms = byte_rate ? (wav->size() - 44) * 1000ull / byte_rate : 2000;
  g_own_sound_start = GetTickCount64();
  g_own_sound_end = g_own_sound_start + length_ms + 200;
  static std::mutex mutex;
  static SoundBytes playing;
  std::lock_guard<std::mutex> lock(mutex);
  PlaySoundW(reinterpret_cast<LPCWSTR>(wav->data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
  playing = wav;
}

Toast::~Toast() { destroy(); }

bool Toast::create(std::function<void()> on_click, const std::string& font_dir) {
  on_click_ = std::move(on_click);
  font_dir_ = font_dir;
  WNDCLASSEXW window_class{};
  window_class.cbSize = sizeof(window_class);
  window_class.lpfnWndProc = &Toast::window_proc;
  window_class.hInstance = GetModuleHandleW(nullptr);
  window_class.hCursor = LoadCursorW(nullptr, IDC_HAND);
  window_class.lpszClassName = L"BuffrX.Toast";
  RegisterClassExW(&window_class);
  const std::wstring caption = wide_path(i18n::tr("BuffrX notification"));
  window_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"BuffrX.Toast",
                            caption.c_str(), WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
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
    DestroyWindow(window_);
    window_ = nullptr;
  }
}

void Toast::show(ToastKind kind, const std::string& title, const std::string& detail, ToastChime chime,
                 bool sound_enabled, const ToastColors& colors, bool show_over_fullscreen, bool panel_in_front, bool compact,
                 bool capture_active, bool sound_while_capturing, bool cards_enabled) {
  SoundBytes sound;
  if (chime != ToastChime::none && sound_resolver_) sound = sound_resolver_(chime);
  Card* card = new Card{kind, title, detail, chime, sound_enabled, show_over_fullscreen, panel_in_front, colors, compact,
                        capture_active, sound_while_capturing, cards_enabled, SoundBytes()};
  card->sound = std::move(sound);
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
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;  // a click must never pull focus away from the game
    case WM_LBUTTONUP:
      if (on_click_) on_click_();
      if (visible_ && !leaving_) {
        leaving_ = true;
        fade_out_at_ = GetTickCount();
        set_fine_timer(true);
        SetTimer(window_, kFadeTimer, kFadeStepMs, nullptr);  // the hold's long wait is over: fade now
      }
      return 0;
    case WM_TIMER: {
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
        set_alpha(static_cast<BYTE>(255 - elapsed * 255 / kFadeOutMs));
      } else {
        const uint32_t elapsed = now - shown_at_;
        if (elapsed >= kFadeInMs) {
          // Fully in: nothing changes until the fade-out, so the timer sleeps through the hold instead of redrawing at 60 Hz.
          set_alpha(255);
          set_fine_timer(false);
          SetTimer(window_, kFadeTimer, std::max<uint32_t>(kFadeStepMs, kFadeInMs + hold_ms_ - elapsed), nullptr);
        } else {
          set_alpha(static_cast<BYTE>(elapsed * 255 / kFadeInMs));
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
  // A warning stays; everything else goes as soon as it has been read (decided with the user, 2026-11-05).
  hold_ms_ = card->compact ? 1200
             : card->kind == ToastKind::update  ? kHoldMsUpdate
             : card->kind == ToastKind::warning ? kHoldMs
                                                : kHoldMsQuiet;
  const bool rendered = render(*card);
  delete card;
  if (!rendered) return;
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
}

void Toast::set_fine_timer(bool on) {
  if (on == fine_timer_) return;
  fine_timer_ = on;
  if (on) timeBeginPeriod(1);
  else timeEndPeriod(1);
}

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

  const float card_width = card.compact ? 150.0f : kWidth;
  const float card_height = card.compact ? 38.0f : kHeight;
  const int width = static_cast<int>(std::lround(card_width * scale));
  const int height = static_cast<int>(std::lround(card_height * scale));
  const int margin = static_cast<int>(std::lround(kMargin * scale));
  const POINT position{info.rcWork.right - width - margin, info.rcWork.top + margin};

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
  HDC screen = GetDC(nullptr);
  memory_dc_ = CreateCompatibleDC(screen);
  bitmap_ = CreateDIBSection(screen, &bitmap_info, DIB_RGB_COLORS, &bits, nullptr, 0);
  ReleaseDC(nullptr, screen);
  if (!memory_dc_ || !bitmap_) return false;
  previous_bitmap_ = SelectObject(memory_dc_, bitmap_);
  std::memset(bits, 0, static_cast<size_t>(width) * height * 4);

  const D2D1_RENDER_TARGET_PROPERTIES properties = D2D1::RenderTargetProperties(
      D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f,
      96.0f);
  ID2D1DCRenderTarget* target = nullptr;
  if (FAILED(factory->CreateDCRenderTarget(&properties, &target))) return false;
  const RECT bounds{0, 0, width, height};
  bool ok = SUCCEEDED(target->BindDC(memory_dc_, &bounds));
  ID2D1SolidColorBrush* brush = nullptr;
  IDWriteTextFormat* title_format = nullptr;
  IDWriteTextFormat* detail_format = nullptr;
  IDWriteInlineObject* ellipsis = nullptr;
  if (ok) {
    target->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale));
    // The interface's face; Consolas from Windows when the runtime's files could not be read. In Chinese the
    // monospaced face has no ideographs and its private collection would stop DirectWrite's own fallback, so
    // the system UI face is used directly.
    IDWriteFontCollection* mono = i18n::chinese() ? nullptr : mono_collection(font_dir_);
    const wchar_t* family = i18n::chinese() ? L"Microsoft YaHei UI" : mono ? L"JetBrains Mono NL" : L"Consolas";
    const wchar_t* locale = i18n::chinese() ? L"zh-CN" : L"en-us";
    ok = SUCCEEDED(target->CreateSolidColorBrush(color(card.colors.surface), &brush)) &&
         SUCCEEDED(writer->CreateTextFormat(family, mono, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
                                            DWRITE_FONT_STRETCH_NORMAL, 13.5f, locale, &title_format)) &&
         SUCCEEDED(writer->CreateTextFormat(family, mono, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL,
                                            DWRITE_FONT_STRETCH_NORMAL, 11.5f, locale, &detail_format));
  }
  if (ok) {
    // One line each, cut with an ellipsis rather than wrapped out of the card.
    const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    if (SUCCEEDED(writer->CreateEllipsisTrimmingSign(detail_format, &ellipsis))) {
      title_format->SetTrimming(&trimming, ellipsis);
      detail_format->SetTrimming(&trimming, ellipsis);
    }
    title_format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    detail_format->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    detail_format->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, 15.5f, 11.0f);

    const uint32_t tone = card.kind == ToastKind::warning ? card.colors.warn : card.colors.accent;
    target->BeginDraw();
    target->Clear(D2D1::ColorF(0, 0, 0, 0));
    // The card as the interface draws a notice: square, a 2 px frame in the notice's tone, and a filled
    // tag that says what kind of notice it is.
    brush->SetColor(color(card.colors.surface, 0.98f));
    target->FillRectangle(D2D1::RectF(0, 0, card_width, card_height), brush);
    brush->SetColor(color(tone));
    target->DrawRectangle(D2D1::RectF(1.0f, 1.0f, card_width - 1.0f, card_height - 1.0f), brush, 2.0f);
    const std::wstring tag_text = wide_path(i18n::tr(card.kind == ToastKind::success   ? "DONE"
                         : card.kind == ToastKind::warning ? "ALERT"
                         : card.kind == ToastKind::update  ? "NEW"
                                                           : "INFO"));
    const D2D1_RECT_F tag_box = D2D1::RectF(16.0f, card_height / 2.0f - 11.0f, 60.0f, card_height / 2.0f + 11.0f);
    target->FillRectangle(tag_box, brush);
    detail_format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    detail_format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    brush->SetColor(color(card.kind == ToastKind::warning ? 0x000000 : card.colors.on_accent));
    target->DrawText(tag_text.c_str(), static_cast<UINT32>(tag_text.size()), detail_format, tag_box, brush);
    detail_format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    detail_format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

    // Every letter is a capital, here as in the panel (decided with the user, 2026-10-25).
    std::wstring title = wide_path(i18n::tr(card.title));
    std::wstring detail = wide_path(i18n::tr(card.detail));
    CharUpperBuffW(title.data(), static_cast<DWORD>(title.size()));
    CharUpperBuffW(detail.data(), static_cast<DWORD>(detail.size()));
    const float text_left = 76.0f;
    const float text_right = card_width - 16.0f;
    brush->SetColor(color(card.colors.ink));
    // How many lines the detail really needs, measured in the face it is drawn in: a character count put a
    // Chinese line of 24 characters on one row where it took two, and the second line was cut off.
    bool short_detail = true;
    if (!detail.empty()) {
      IDWriteTextLayout* layout = nullptr;
      if (SUCCEEDED(writer->CreateTextLayout(detail.c_str(), static_cast<UINT32>(detail.size()), detail_format,
                                             text_right - text_left, 100.0f, &layout))) {
        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(layout->GetMetrics(&metrics))) short_detail = metrics.lineCount <= 1;
        layout->Release();
      }
    }
    const float title_top = detail.empty() ? (card_height - 20.0f) / 2.0f : short_detail ? 26.0f : 16.0f;
    target->DrawText(title.c_str(), static_cast<UINT32>(title.size()), title_format,
                     D2D1::RectF(text_left, title_top, text_right, title_top + 20.0f), brush);
    if (!detail.empty()) {
      brush->SetColor(color(card.colors.muted));
      target->DrawText(detail.c_str(), static_cast<UINT32>(detail.size()), detail_format,
                       D2D1::RectF(text_left, short_detail ? 51.0f : 41.0f, text_right, short_detail ? 84.0f : 85.0f), brush);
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

void Toast::set_alpha(BYTE alpha) {
  if (!memory_dc_) return;
  POINT origin{0, 0};
  BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
  HDC screen = GetDC(nullptr);
  UpdateLayeredWindow(window_, screen, &position_, &size_, memory_dc_, &origin, 0, &blend, ULW_ALPHA);
  ReleaseDC(nullptr, screen);
}

void Toast::hide() {
  if (window_) {
    KillTimer(window_, kFadeTimer);
    set_fine_timer(false);
    if (visible_) ShowWindow(window_, SW_HIDE);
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
