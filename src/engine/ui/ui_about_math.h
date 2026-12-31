#pragma once
// The About page's play (picked by the owner from mocks, 2026-12-23): the logo's comet slam, the light round the sheet on
// entering, and the easter egg. Times are seconds on one monotonic clock. What is drawn is worked out from the state and
// the time, so no timer runs.
#include <algorithm>
#include <cmath>
#include <vector>

#include "../../shared/l10n.h"

namespace bx::ui {

constexpr double kAboutHit = 0.75;      // the comet's run, to the hit
constexpr double kAboutSettle = 0.45;   // the filled mark slams and comes to rest
constexpr double kAboutImpact = 0.7;    // burst and sparks, from the hit
constexpr double kAboutFlare = 0.9;     // the border's flare, from the hit
constexpr double kAboutIdle = 1.5;      // a pause this long forgets the clicks
constexpr double kAboutFall = 1.14;     // the broken mark has landed
constexpr double kAboutToastAt = 0.8;   // the achievement rises
constexpr double kAboutBack = 2.6;      // the mark is back, in shades
constexpr double kAboutToastEnd = 6.5;
constexpr double kAboutRipple = 0.45;   // the ring a press leaves at the pointer
constexpr double kAboutFinal = 0.7;     // the last count stays, with a bigger ring
constexpr double kAboutPop = 0.2;       // the mark's own answer to one press
constexpr int kAboutBreak = 30;

struct AboutPlay {
  double entered = -100, slam = -100, broke = -100, last_click = -100;  // broke below 0: not broken
  double pressed = -100;
  float x = 0, y = 0;  // where the last press was, for its ring
  int clicks = 0;
};

struct AboutFrame {
  float trace = 1, trace_line = 0;        // the comet's place on the outline and the traced line's strength
  float scale = 1, solid = 1, flash = 0;  // the filled mark
  float impact = -1;                      // 0..1 burst and sparks, below 0 none
  float border = 1, trail = 0, flare = 0;
  bool border_lit = true;
  float fall = 0, angle = 0;              // design px down, degrees
  float toast = -1;                       // 0..1 risen, below 0 none
  float heat = 0;                         // 0..1, how close the mark is to breaking
  float shake = 0;                        // design px sideways, after a press
  float ripple = -1;                      // 0..1 the press ring, below 0 none
  int count = 0;                          // presses to show at the pointer, 0 none
  float count_alpha = 0;
  const char* line = nullptr;             // what the mark says; null: the love line
  bool shades = false;
  bool moving = false;                    // draw at the display's rate
  bool waiting = false;                   // something is due: look again soon
};

// Entering the page starts everything over.
inline void about_enter(AboutPlay& play, double now) {
  play = AboutPlay{};
  play.entered = play.slam = now;
}

inline double about_slam_at(const AboutPlay& play, double now) {
  const double back = play.broke + kAboutBack;
  return play.broke >= 0 && now >= back && play.slam < back ? back : play.slam;
}

// A press on the mark. It only answers that press (a pop, a flash, sparks, the count): the comet's line is for entering the page and
// for the comeback, and drawn again on every press it made the mark feel slow.
inline void about_click(AboutPlay& play, double now) {
  if (play.broke >= 0 && now - play.broke < kAboutBack) return;
  play.pressed = now;
  if (play.broke >= 0) return;
  if (now - play.last_click > kAboutIdle) play.clicks = 0;
  play.last_click = now;
  if (++play.clicks >= kAboutBreak) play.broke = now;
}

// `motion` off (Windows' "show animations"): the mark stands still and the words and the achievement still come.
inline AboutFrame about_frame(const AboutPlay& play, double now, bool motion) {
  AboutFrame f;
  auto part = [](double t, double span) { return static_cast<float>(std::clamp(t / span, 0.0, 1.0)); };
  auto out = [](float t) { return 1 - (1 - t) * (1 - t) * (1 - t); };
  auto smooth = [](float t) { return t * t * (3 - 2 * t); };
  auto mix = [](float a, float b, float t) { return a + (b - a) * t; };

  const bool broken = play.broke >= 0;
  const double since_broke = now - play.broke;
  const bool clicking = !broken && play.clicks > 0 && now - play.last_click <= kAboutIdle;
  if (broken) {
    f.line = since_broke < kAboutBack ? tr("Great. You broke it.") : tr("Fine. I still love you.");
    f.shades = since_broke >= kAboutBack;
    if (since_broke >= kAboutToastAt && since_broke < kAboutToastEnd) f.toast = motion ? out(part(since_broke - kAboutToastAt, 0.3)) : 1;
  } else if (clicking) {
    f.heat = static_cast<float>(play.clicks) / kAboutBreak;
    static const char* const quips[] = {N_("Yes, it clicks."), N_("Still clicking?"), N_("The B has feelings,\nyou know."), N_("Four more and it snaps.")};
    // At presses 5, 12, 19 and 26: the last one is four short of the break.
    if (play.clicks >= 5) f.line = tr(quips[std::min((play.clicks - 5) / 7, 3)]);
  }
  // The count stays by the pointer while it is live, and its last number outlives the break for a moment.
  const double since_click = now - play.last_click, since_press = now - play.pressed;
  const bool last = broken && since_broke < kAboutFinal;
  if (clicking || last) {
    f.count = play.clicks;
    f.count_alpha = !motion ? 1 : part(last ? kAboutFinal - since_broke : kAboutIdle - since_click, 0.3);
  }
  // A little longer than what it waits for: the frame that takes the words or the achievement away is owed too.
  f.waiting = broken ? since_broke < kAboutToastEnd + 0.25 : play.clicks > 0 && since_click <= kAboutIdle + 0.25;
  if (!motion) return f;

  const double ring = last ? kAboutFinal : kAboutRipple;
  if (since_press < ring) f.ripple = part(since_press, ring);
  if (since_press < 0.25 && !broken) {
    f.shake = static_cast<float>(std::sin(since_press * 70) * 7 * (1 - since_press / 0.25)) * f.heat;
  }

  // A mark that broke in the middle of a slam falls filled.
  const double slam = broken && since_broke < kAboutBack ? 100 : now - about_slam_at(play, now);
  const float pop = since_press < kAboutPop && !(broken && since_broke < kAboutBack) ? static_cast<float>(std::sin(since_press / kAboutPop * 3.14159265)) : 0.0f;
  if (slam < kAboutHit) {
    f.trace = smooth(part(slam, kAboutHit));
    f.trace_line = 1;
    f.solid = 0;
  } else {
    const double after = slam - kAboutHit;
    f.trace_line = 1 - part(after, 0.35);
    const float u = part(after, kAboutSettle);
    if (u < 0.35f) {
      const float k = out(u / 0.35f);
      f.scale = mix(1.55f, 0.86f, k);
      f.solid = f.flash = k;
    } else if (u < 0.65f) {
      const float k = out((u - 0.35f) / 0.3f);
      f.scale = mix(0.86f, 1.07f, k);
      f.flash = 1 - k;
    } else {
      f.scale = mix(1.07f, 1.0f, out((u - 0.65f) / 0.35f));
    }
    if (after < kAboutImpact) f.impact = part(after, kAboutImpact);
  }

  if (pop > 0 && f.solid == 1) {
    f.scale *= 1 + 0.12f * pop;
    f.flash = std::max(f.flash, 0.7f * pop);
  }

  // Every press throws the hit's burst and sparks again (owner, 2026-12-23).
  if (since_press < kAboutImpact && !(broken && since_broke < kAboutBack)) f.impact = part(since_press, kAboutImpact);

  const double entry = now - play.entered;
  if (entry < kAboutHit) {
    f.border = smooth(part(entry, kAboutHit));
    f.trail = 1;
    f.border_lit = false;
  } else {
    const double after = entry - kAboutHit;
    f.trail = 1 - part(after, 0.35);
    if (after < kAboutFlare) f.flare = after < 0.11 ? part(after, 0.11) : 1 - part(after - 0.11, kAboutFlare - 0.11);
  }

  if (broken && since_broke < kAboutBack) {
    // A wobble, the drop, one bounce, and it stays down until it is put back.
    const float t = static_cast<float>(since_broke);
    if (t < 0.15f) {
      f.angle = -12 * smooth(t / 0.15f);
    } else if (t < 0.27f) {
      f.angle = mix(-12, 9, smooth((t - 0.15f) / 0.12f));
    } else if (t < 0.76f) {
      const float k = (t - 0.27f) / 0.49f;
      f.fall = 270 * k * k;
      f.angle = mix(9, 78, k * k);
    } else if (t < 0.95f) {
      const float k = out((t - 0.76f) / 0.19f);
      f.fall = mix(270, 236, k);
      f.angle = mix(78, 88, k);
    } else {
      const float k = part(t - 0.95, kAboutFall - 0.95);
      f.fall = mix(236, 270, k * k);
      f.angle = mix(88, 96, k);
    }
  }

  f.moving = slam < kAboutHit + kAboutImpact || entry < kAboutHit + kAboutFlare || f.impact >= 0 || f.ripple >= 0 || last ||
             (clicking && since_click > kAboutIdle - 0.3) ||
             (broken && (since_broke < kAboutFall || (f.toast >= 0 && f.toast < 1)));
  return f;
}

// The outline without points closer than `gap` to the one before: a wide stroke folds over itself on very short
// segments and leaves specks.
template <typename Point>
std::vector<Point> loop_thinned(const std::vector<Point>& loop, float gap) {
  std::vector<Point> out;
  out.reserve(loop.size());
  for (const Point& p : loop) {
    if (out.empty() || std::hypot(p.x - out.back().x, p.y - out.back().y) >= gap) out.push_back(p);
  }
  if (out.size() > 2 && std::hypot(out.front().x - out.back().x, out.front().y - out.back().y) < gap) out.pop_back();
  return out;
}

// The part of a closed outline between two fractions of its length, as an open line. Empty when there is nothing to draw.
template <typename Point>
std::vector<Point> loop_part(const std::vector<Point>& loop, float from, float to) {
  std::vector<Point> out;
  from = std::clamp(from, 0.0f, 1.0f);
  to = std::clamp(to, 0.0f, 1.0f);
  if (loop.size() < 2 || to <= from) return out;
  out.reserve(loop.size() + 1);
  auto length = [&](size_t i) {
    const Point& a = loop[i];
    const Point& b = loop[(i + 1) % loop.size()];
    return std::hypot(b.x - a.x, b.y - a.y);
  };
  float total = 0;
  for (size_t i = 0; i < loop.size(); ++i) total += length(i);
  const float start = from * total, end = to * total;
  float at = 0;
  for (size_t i = 0; i < loop.size() && at < end; ++i) {
    const float step = length(i);
    const Point& a = loop[i];
    const Point& b = loop[(i + 1) % loop.size()];
    auto point = [&](float distance) {
      const float t = step > 0 ? (distance - at) / step : 0.0f;
      return Point{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
    };
    if (at + step > start) {
      if (out.empty()) out.push_back(point(std::max(start, at)));
      out.push_back(point(std::min(end, at + step)));
    }
    at += step;
  }
  return out;
}

}  // namespace bx::ui
