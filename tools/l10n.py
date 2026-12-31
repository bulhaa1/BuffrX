"""The interface's languages: collects the English texts, checks the translations, builds the fonts.

  py -I tools/l10n.py collect            writes locales/source.json and locales/messages.json from the sources
  py -I tools/l10n.py check              every language against the sources; exit code 1 when something is wrong
  py -I tools/l10n.py pseudo             writes locales/xx.json, a made-up language that shows what is not translated
  py    tools/l10n.py fonts <folder>     cuts the fonts for the scripts JetBrains Mono does not have, out of the Noto Sans variable
                                         fonts in <folder> (needs fonttools)
  py -I tools/l10n.py desktop <file>...  adds the languages to Linux menu entries

How it works and how to add a language: locales/README.md.
"""
import json
import re
import sys
import tempfile
from html import unescape as unescape_html
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LOCALES = ROOT / "locales"

# Where the engine makes sentences of its own that reach the person: errors, notices, cards. They are collected without a mark
# and translated where they are shown (tr_message). Everything else needs tr(), trf(), trn() or N_().
ENGINE = """app_loop audio_auto audio_layout audio_mixer audio_router audio_routing capture_patch_policy commands config desktop
discord_webhook driver_fault encode_image encoder_failover encoder_controller gnome_keys gpu_policy hdr_export hdr_policy hotkeys import_clips
libobs_guard link main media media_export media_preview memory_policy mixer_status obs_host obs_host_capture_recovery
obs_host_controller obs_host_speed platform recovery_policy saved_replay session_store share short_link sway_keys hyprland_keys
picked_screens notice notice_policy update_download update_apply update_feed update_installer clip_player web_clip ui_bridge ui_images
windowed_game capture_recovery restart_gate elevation_policy tray https_upload timeline_state rec_mark speed_check media_card
library link_math""".split()

# Calls whose texts nobody reads in the interface.
NOT_SHOWN = re.compile(
    r"^(BX_LOG\w*|log|note|trace|find|rfind|strstr|starts_with|ends_with|contains|write_file_atomic|set_class_value|CreateFontW|RegGetValueA?|"
    r"read_small_file|obs_\w+|create_source|queue_replan|pa_context_new|Reg\w+|fopen|has|is|\w*receive_name_is_safe|in_videos|"
    r"(std::)?f?printf|(std::)?fputs|OutputDebugString\w?|throw_error|event|command|dlopen|dlsym|getenv|setenv|CreateMutexA?|CreateWindow\w*|"
    r"RegisterClass\w*|update_audio_channel|video_encoder_create|scene_create_private|check|smoke|expect)$")
NOT_SHOWN_TEXT = re.compile(
    r"^(BUFFRX_|BuffrX (app|display|mixer|mic|Track|Mix\b|Apps|Spare|Desktop$|Microphone$|video$|capture|standby|recording( video|$| audio)|replay|Timeline$|"
    r"Other audio$|game audio$|all displays|share secret|sealed|Engine$|speed|audio watch|debug|desktop audio)|void |Content-|EXPORT_|SIMULATED|test:|"
    r"Windows build|Media Foundation|Attempted to|Failed to |Seems the|Couldn't open QSV|Error querying|Device Remove|Additional information|UDTA|"
    r"Changing video frame|App info not found|SOFTWARE|HTTP/|User-Agent|auto game capture$|system volume information$|shared with me$|a hotkey action$|the engine tick$|"
    r"the pipe|FF_)|BUFFRX_|libobs (scale|was|retained|returned)|\bdo(es)? not fit libobs|^[a-z_]+\.[a-z_]+[ :]|: level is|: area is|audio_sources|"
    r"compatibility report|self-test report|debug bundle|gamescope-session|--version|injected initialization|file_format_version|"
    r"no source to follow|HDR no GPU|at_ms must|spare_spans|audio_map|^files (is|must)|^output is required|end_in_last|^\W*$|"
    r"scene (could not be created|items)|^Clip 20|^Shared clip\.|Radeon ReLive|SteelSeries|NVIDIA App|AMD Adrenalin|OBS Studio|Snipping Tool|"
    r"Streamlabs|Xbox Game|Logitech|NVIDIA Broadcast|topology|planned again|checking capture recovery|adapter|still held by their writer|"
    r"^(select|insert|update|delete) |<[a-z ]+>|</|\bhttps?://(?!discord)|=\{|;\s*$|^\{\w+\}$|"
    r"%[-+.\d]*[a-zA-Z]|^\.pushsection|unbindsym|bindsym|^Accept: |^\\\\?\w+[ \w]*\\|LIVE_|== |^\"|\} --|^--|^clip picture|texture-amf|^BuffrX \{\w+\}$|"
    r"^(exported clips|shared clips|saved clips|my clips|replay buffers?|full sessions|screen recordings?|game capture|display capture|window capture|"
    r"manual recordings?|vlc record|whatsapp video|save clip|expand notification|AV1 10-bit|HEVC Main10|Game Capture|Wave Link|no such property|not registered|"
    r"unknown (command|view|folder).*|malformed request.*|lease .*|profile \{n\}|has (a poster|thumbnails|levels)|only timeline footage.*|(is|opens) .*this way|"
    r"a test fault|1080p60 default|720p30 compatibility|requested HDR|no (GPU conversion|canvas scale)|effort .*|full speed.*|healthy for .*|the tick|a main-loop stall|"
    r"the \{action\} action|starting up|buffer \{\w+\}|the reply is too large.*|no session open|not the open session|legacy_blocked.*|dynamic_range must.*|"
    r"\(run .*|\(reported .*|it drives the captured.*|any fullscreen game|engine error:.*|no HDR input|SDR was asked|keeping HDR|webhook .*|webhook|"
    r"(an?|the) .*(is running; the next tick follows|the next tick asks again)|the release has no.*|no such app|a marker id is needed|unsafe session id|"
    r"a file to write is needed|the capture file must.*|refusing to delete.*|the session index (is not|names).*|: (no memory|this FFmpeg.*)|"
    r"speed check .*|no video encoder or controller levels.*|\{n\}% of the pictures.*|High FPS|Long Buffer|; explicit HDR.*|; HDR does.*|; the file was kept.*)$")

HUMAN = re.compile(r"[A-Za-z]{2,}")


def unescape(text):
    out = bytearray()
    i = 0
    simple = {"n": 10, "t": 9, "r": 13, "0": 0, "a": 7, "b": 8, "f": 12, "v": 11, "e": 27}
    while i < len(text):
        c = text[i]
        if c != "\\":
            out += c.encode("utf-8")
            i += 1
            continue
        n = text[i + 1]
        if n == "x":
            m = re.match(r"[0-9A-Fa-f]+", text[i + 2:])
            out.append(int(m[0], 16) & 255)
            i += 2 + len(m[0])
        elif n in "uU":
            m = re.match(r"\{([0-9A-Fa-f]+)\}|([0-9A-Fa-f]{4})", text[i + 2:])
            out += chr(int(m[1] or m[2], 16)).encode("utf-8", "surrogatepass")
            i += 2 + len(m[0])
        elif n == "\n":
            i += 2
        elif n in simple:
            out.append(simple[n])
            i += 2
        else:
            out += n.encode("utf-8")
            i += 2
    return out.decode("utf-8", "replace")


class Source:
    """A file with its literals: `code` has them (and the comments) blanked, so brackets and operators can be counted."""

    def __init__(self, path):
        self.path = path
        self.text = text = path.read_text(encoding="utf-8")
        page = path.suffix in (".ts", ".tsx", ".mts")
        code = list(text)
        found = []
        i, n = 0, len(text)

        def wipe(a, b, mark=" "):
            for k in range(a, b):
                if code[k] != "\n":
                    code[k] = mark

        inside = []  # one count of open braces for each `...${` being read: what stands in it is code

        while i < n:
            c = text[i]
            if inside and c in "{}" and (c == "{" or inside[-1]):
                inside[-1] += 1 if c == "{" else -1
                i += 1
            elif page and (c == "`" or (inside and c == "}")):
                end = i + 1
                while end < n and text[end] != "`" and not text.startswith("${", end):
                    end += 2 if text[end] == "\\" else 1
                stop = end + (2 if text.startswith("${", end) else 1)
                whole = c == "`" and text[end:end + 1] == "`"
                found.append([i, stop, unescape(text[i + 1:end]) if whole else None])
                wipe(i, stop, '"')
                if c == "}":
                    inside.pop()
                if stop == end + 2:
                    inside.append(0)
                i = stop
            elif text.startswith("//", i) and not (page and i and text[i - 1] == ":"):
                end = text.find("\n", i)
                end = n if end < 0 else end
                wipe(i, end)
                i = end
            elif text.startswith("/*", i):
                end = text.find("*/", i) + 2
                wipe(i, end)
                i = end
            elif not page and c == "R" and text.startswith('R"', i) and not text[i - 1].isalnum():
                m = re.match(r'R"([^(]*)\(', text[i:])
                end = text.find(")" + m[1] + '"', i) + len(m[1]) + 2
                wipe(i, end, "R")
                i = end
            elif c == '"' or (page and c == "'"):
                if page and c == "'" and i and text[i - 1].isalnum() and not re.search(r"\b(return|case|from|import|typeof|in|of)$", text[max(0, i - 8):i]):
                    i += 1  # an apostrophe in the text of an element
                    continue
                end = i + 1
                while end < n and text[end] != c and text[end] != "\n":
                    end += 2 if text[end] == "\\" else 1
                if end >= n or text[end] != c:
                    i += 1
                    continue
                found.append([i, end + 1, unescape(text[i + 1:end])])
                wipe(i, end + 1, '"')
                i = end + 1
            elif not page and c == "'" and not (i and text[i - 1].isalnum()):
                end = i + 1
                while text[end] != "'":
                    end += 2 if text[end] == "\\" else 1
                wipe(i, end + 1, "'")
                i = end + 1
            else:
                i += 1
        self.code = "".join(code)
        self.literals = []
        for a, b, value in found:
            last = self.literals[-1] if self.literals else None
            if not page and last and value is not None and last[2] is not None and not self.code[last[1]:a].strip():
                self.literals[-1] = (last[0], b, last[2] + value)
            else:
                self.literals.append((a, b, value))

    def line(self, at):
        return self.text.count("\n", 0, at) + 1

    def around(self, at):
        """The call or bracket a position is inside of: its name, or the bracket itself."""
        depth = 0
        for i in range(at - 1, max(-1, at - 6000), -1):
            c = self.code[i]
            if c in ")]}":
                depth += 1
            elif c in "([{":
                if depth == 0:
                    name = re.search(r"([\w:]+)$", self.code[max(0, i - 80):i].rstrip())
                    return (name[1] if name else "") if c == "(" else c, i
                depth -= 1
            elif c == ";" and depth == 0:
                return ";", i
        return "", 0

    def arguments(self, open_at):
        """The (start, end) of each argument of the call whose bracket is at open_at."""
        depth, start, out = 0, open_at + 1, []
        for i in range(open_at, len(self.code)):
            c = self.code[i]
            if c in "([{":
                depth += 1
            elif c in ")]}":
                depth -= 1
                if depth == 0:
                    out.append((start, i))
                    return out
            elif c == "," and depth == 1:
                out.append((start, i))
                start = i + 1
        return out


def keys_in(source, a, b):
    """The texts an argument can be: every literal in it but the ones it compares with or looks up."""
    out = []
    for x, y, value in source.literals:
        if x < a or y > b or value is None:
            continue
        before = source.code[a:x].rstrip()
        after = source.code[y:b].lstrip()
        if before.endswith(("==", "!=", "[")) or after.startswith(("==", "!=")):
            continue
        if before.endswith("("):
            name = re.search(r"([\w:]+)\s*\($", before)
            if name and name[1] not in ("per_system", "tr", "N_", "return", "std::string", "perSystem"):
                continue
        out.append(value)
    return out


def marked(source, add):
    for m in re.finditer(r"(?<![\w.])(?:bx::)?(tr|trf|trn|tr_id|N_)\(", source.code):
        if re.search(r"(inline|define|function|const char\*|std::string)\s+(bx::)?$", source.code[max(0, m.start() - 24):m.start()]):
            continue
        args = source.arguments(m.end() - 1)
        if not args:
            continue
        where = f"{source.path.relative_to(ROOT).as_posix()}:{source.line(m.start())}"
        if m[1] == "trn":
            one, other = keys_in(source, *args[0]), keys_in(source, *args[1]) if len(args) > 1 else []
            if len(one) != len(other) or not one:
                raise SystemExit(f"{where}: trn needs its two forms, written out side by side")
            for a, b in zip(one, other):
                add(b, where, one=a)
        else:
            for key in keys_in(source, *args[0]):
                add(key.split("##")[0], where)


def operands(source, a, b):
    """The sum a literal is part of, as a list of (start, end)."""
    code = source.code

    def stop(i):
        c = code[i]
        return c in ",;?=" or (c == ":" and code[i - 1] != ":" and code[i + 1:i + 2] != ":") or code[i:i + 2] in ("&&", "||", "<<", "!=")

    while code[:a].endswith("std::string(") and code[b:b + 1] == ")":  # a literal made a string so that it can be added to
        a, b = a - len("std::string("), b + 1
    left, depth = a - 1, 0
    while left >= 0:
        c = code[left]
        if c == "}" and depth == 0 and code[left + 1] in "\r\n":  # the end of the block before
            break
        if c in ")]}":
            depth += 1
        elif c in "([{":
            if depth == 0:
                break
            depth -= 1
        elif depth == 0 and stop(left):
            left += code[left:left + 2] in ("&&", "||", "<<")
            break
        left -= 1
    left += 1
    right, depth = b, 0
    while right < len(code):
        c = code[right]
        if c in "([{":
            depth += 1
        elif c in ")]}":
            if depth == 0:
                break
            depth -= 1
        elif depth == 0 and stop(right):
            break
        right += 1
    head = re.match(r"\s*(?:else\s+)?(?:if|for|while)\s*\(", code[left:right])
    if head:
        depth = 0
        for i in range(left + head.end() - 1, right):
            depth += code[i] == "("
            depth -= code[i] == ")"
            if depth == 0:
                left = i + 1
                break
    skip = re.match(r"\s*(?:return\b)?\s*", code[left:right])
    left += skip.end()
    out, start, depth = [], left, 0
    for i in range(left, right):
        c = code[i]
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        elif c == "+" and depth == 0 and code[i + 1] != "+" and code[i - 1] != "+":
            out.append((start, i))
            start = i + 1
    out.append((start, right))
    return out


def value_name(expression):
    known = {"std::to_string": "n", "encoder_name": "encoder", "format_bytes": "size", "keys_of": "key"}
    m = re.match(r"([\w:]+)\(", expression)
    if m and m[1] in known:
        return known[m[1]]
    field = re.findall(r'\["(\w+)"\]', expression)
    words = [w for w in re.findall(r"[A-Za-z_]\w*", re.sub(r'"[^"]*"', "", expression))
             if w not in ("std", "string", "c_str", "static_cast", "as_string", "first", "size", "str")]
    return re.sub(r"(_text|_label|_name|_display)?_*$", "", (field or words or ["value"])[-1].lower()) or "value"


def sentences(source, add):
    """The engine's own sentences: a literal, or a sum of literals and values as "Could not open {file}." """
    literals = {(a, b): value for a, b, value in source.literals}
    done = set()
    for a, b, value in source.literals:
        if value is None or a in done or not HUMAN.search(value):
            continue
        around, at = source.around(a)
        name = around.split("::")[-1]
        outer = source.around(at)[0] if around in ("{", "std::string", "") else ""
        if NOT_SHOWN.match(name) or NOT_SHOWN.match(around) or NOT_SHOWN.match(outer.split("::")[-1]) or name in ("tr", "trf", "trn", "N_", "tr_id"):
            continue
        forms = [("", [])]
        for x, y in operands(source, a, b):
            part = source.text[x:y]
            x += len(part) - len(part.lstrip())
            part = part.strip()
            y = x + len(part)
            inside = [(p, q, v) for p, q, v in source.literals if x <= p and q <= y and v is not None]
            options = None
            if (x, y) in literals and literals[(x, y)] is not None:
                options = [literals[(x, y)]]
            elif len(inside) == 1 and re.fullmatch(r'(std::string|N_)\("+\)', source.code[x:y]):
                options = [inside[0][2]]
            elif re.search(r"\?", source.code[x:y]) and len(inside) == 2 and re.search(r'\?\s*(std::string\()?"+\)?\s*:\s*"+\)*$', source.code[x:y]):
                options = [v for _, _, v in inside]
            if options is not None:
                done.update(p for p, _, _ in inside)
                forms = [(text + o, names) for text, names in forms for o in options]
                continue
            word = base = value_name(part)
            names = forms[0][1]
            i = 2
            while word in names:
                word = f"{base}{i}"
                i += 1
            forms = [(text + "{" + word + "}", known + [word]) for text, known in forms]
        done.add(a)
        for text, _ in forms:
            fixed = re.sub(r"\{\w+\}", "", text)
            text = text.strip()
            if " " not in text or not HUMAN.search(fixed) or len(re.sub(r"\W", "", fixed)) < 5 or NOT_SHOWN_TEXT.search(text):
                continue
            if "}{" in text:
                print(f"{source.path.name}:{source.line(a)}: two values side by side cannot be told apart: {text}", file=sys.stderr)
            add(text, f"{source.path.relative_to(ROOT).as_posix()}:{source.line(a)}", message=True)


def release_notes(add):
    """The "What's new" sheet, cut as notes_body (ui_parts.cpp) cuts it: a heading, a tag, a bold lead, the words after it."""
    path = ROOT / "src/engine/whats_new.h"
    text = path.read_text(encoding="utf-8")
    body = re.search(r'R"\((.*?)\)"', text, re.S)
    first = text.count("\n", 0, body.start(1)) + 1
    for number, line in enumerate(body[1].split("\n"), first):
        where = f"{path.relative_to(ROOT).as_posix()}:{number}"
        line = re.sub(r"\[([^\]]*)\]\([^)]*\)", r"\1", line.strip())
        if line.startswith("#"):
            add(line.lstrip("# "), where)
            continue
        line = re.sub(r"^[-*] ", "", line)
        tag = re.match(r"(Improved|Fixed): |\*\*(New)[.:]?\*\*[ :-]*", line)
        lead = re.match(r"\*\*(.+?)[.:]*\*\*[ :-]*", line)
        if tag:
            line = line[tag.end():]
            add(tag[1] or tag[2], where)
            line = line[:1].upper() + line[1:]
        elif lead:
            add(lead[1], where)
            line = line[lead.end():]
        if line:
            add(line.replace("**", ""), where)


def shell_words(path, add):
    """The window shell's own texts (words::tr) and the errors it hands to the page."""
    code = path.read_text(encoding="utf-8").split("#[cfg(test)]\nmod tests")[0]
    text = r'"((?:[^"\\]|\\.)*)"'
    for m in re.finditer(r"words::tr\(" + text + r"|\bErr\((?:format!\()?" + text + r"|\"error\": " + text, code):
        key = unescape(m[1] or m[2] or m[3])
        where = f"{path.relative_to(ROOT).as_posix()}:{code.count(chr(10), 0, m.start()) + 1}"
        if m[1]:
            add(key, where)
        elif " " in key and "{flag}" not in key and "{id}" not in key:
            add(re.sub(r"\{\}", "{n}", key), where, message=True)


def page_words(path, add):
    """The texts written in a page's HTML, as trPage (ui/src/lib/l10n.ts) reads them."""
    html = path.read_text(encoding="utf-8")
    where = path.relative_to(ROOT).as_posix()
    body = re.sub(r"<!--.*?-->|<(kbd|script|style)\b.*?</\1>", "", html[html.index("<body"):], flags=re.S)
    for text in re.findall(r">([^<]+)<", body) + re.findall(r'(?:title|aria-label)="([^"]+)"', body):
        text = unescape_html(text.strip())
        if not re.fullmatch(r"\d+s", text):
            add(text, where)


def collect():
    texts = {}

    def add(key, where, one=None, message=False):
        if not key.strip() or not re.search(r"[A-Za-z]", re.sub(r"\{\w+\}", "", key)):
            return
        entry = texts.setdefault(key, {"where": []})
        if one is not None:
            entry["one"] = one
        if message:
            entry["message"] = True
        if len(entry["where"]) < 4 and where not in entry["where"]:
            entry["where"].append(where)

    files = [p for folder in ("src/engine", "src/platform", "src/shared", "src/launcher") for p in sorted((ROOT / folder).rglob("*")) if p.suffix in (".cpp", ".h")]
    pages = [p for p in sorted((ROOT / "ui/src").rglob("*")) if p.suffix in (".ts", ".tsx") and ".test." not in p.name]
    order = {"ui": 0}
    for path in sorted(files, key=lambda p: (order.get(p.parent.name, 1), p.as_posix())) + pages:
        if path.name == "l10n.h":
            continue
        source = Source(path)
        marked(source, add)
        if path.stem in ENGINE and path.suffix in (".cpp", ".h") and not (path.parent.name == "ui" and path.stem not in ("web_clip", "ui_bridge", "ui_images")):
            sentences(source, add)
    for path in sorted((ROOT / "src-tauri/src").glob("*.rs")):
        shell_words(path, add)
    page_words(ROOT / "ui/timeline.html", add)
    for m in DESKTOP_LINE.finditer(DESKTOP.read_text(encoding="utf-8")):
        add(m[2], DESKTOP.relative_to(ROOT).as_posix())
    release_notes(add)
    return texts


def write_json(path, value):
    path.write_text(json.dumps(value, ensure_ascii=False, indent=1) + "\n", encoding="utf-8", newline="\n")


def pseudo(text):
    """Accented, in brackets and two fifths longer: what stays plain on the screen is not translated, what is cut has no room."""
    accents = str.maketrans("aceinosuyzACEINOSUYZ", "\u00e4\u00e7\u00e9\u00ef\u00f1\u00f6\u0161\u00fc\u00fd\u017e\u00c4\u00c7\u00c9\u00cf\u00d1\u00d6\u0160\u00dc\u00dd\u017d")
    parts = re.split(r"(\{\w+\})", text)
    body = "".join(p if p.startswith("{") and p.endswith("}") else p.translate(accents) for p in parts)
    return "[" + body + "~" * max(1, round(len(re.sub(r"\{\w+\}", "", text)) * 0.35)) + "]"


# The plural forms a language needs for whole numbers (CLDR); the rest have one and other.
PLURALS = {"ru": "one few many", "uk": "one few many", "pl": "one few many", "cs": "one few other", "ro": "one few other",
           "ar": "zero one two few many other", "he": "one two other",
           **dict.fromkeys(("ja", "ko", "zh-CN", "zh-TW", "vi", "id"), "other")}
# Letters a text of the language must hold, for the ones that do not use the Latin alphabet.
SCRIPT = {"ru": "\u0400-\u04ff", "uk": "\u0400-\u04ff", "el": "\u0370-\u03ff", "ar": "\u0600-\u06ff", "fa": "\u0600-\u06ff", "he": "\u0590-\u05ff",
          "ja": "\u3040-\u30ff\u4e00-\u9fff", "ko": "\uac00-\ud7af", "zh-CN": "\u4e00-\u9fff", "zh-TW": "\u4e00-\u9fff"}
# Names that stay as they are in every language.
NAMES = re.compile(r"\b(BuffrX|Discord|NVIDIA|AMD|Intel|OBS|YouTube|TikTok|Instagram|Facebook|Reddit|GitHub|Windows|Linux|Steam|PlayStation|HDR|SDR|"
                   r"AV1|HEVC|NVENC|MP4|GPU|CPU|FPS|PQ|HLG|webhook)\b")


def problems(language, source, words):
    """What is wrong (must be fixed) and what only looks odd, as (wrong, odd) lists of lines."""
    wrong, odd = [], []
    for key in words:
        if key not in source:
            wrong.append(f"not in the sources: {key!r}")
    forms = PLURALS.get(language, "one other").split()
    for key, about in source.items():
        value = words.get(key)
        if "one" in about:
            if not isinstance(value, dict) or set(value) != set(forms):
                wrong.append(f"needs the forms {forms}: {key!r}")
                continue
            texts = [value[form] for form in forms]
        elif isinstance(value, str):
            texts = [value]
        else:
            wrong.append(f"missing: {key!r}")
            continue
        marks = set(re.findall(r"\{\w+\}", key))
        for text in texts:
            line = f"{key!r} -> {text!r}"
            found = set(re.findall(r"\{\w+\}", text))
            if not text.strip():
                wrong.append(f"empty: {key!r}")
            elif found - marks or marks - found - ({"{n}"} if "one" in about else set()):
                wrong.append(f"values in braces: {line}")
            elif text.count("\n") != key.count("\n") or text[:1].isspace() != key[:1].isspace() or text[-1:].isspace() != key[-1:].isspace():
                wrong.append(f"spaces or line breaks: {line}")
            elif re.search(r"[\ufffd\u200b\u200e\u200f\u202a-\u202e\u2066-\u2069]|\u00c3[\u0080-\u00bf]|[\u0660-\u0669\u06f0-\u06f9]", text) or text.count("{") != len(re.findall(r"\{\w+\}", text)) + key.count("{") - len(re.findall(r"\{\w+\}", key)):
                wrong.append(f"broken or hidden characters: {line}")
            else:
                plain = re.sub(r"\{\w+\}", " ", key)
                if language in SCRIPT and re.search(r"[a-z]{3}", NAMES.sub("", plain)) and not re.search(f"[{SCRIPT[language]}]", text):
                    odd.append(f"not translated: {line}")
                if sorted(set(NAMES.findall(key))) != sorted(set(NAMES.findall(text)) & set(NAMES.findall(key))):
                    odd.append(f"a name is gone: {line}")
                if sorted(re.findall(r"\d+", plain)) != sorted(re.findall(r"\d+", re.sub(r"\{\w+\}", " ", text))):
                    odd.append(f"numbers: {line}")
                if len(key) <= 24 and len(text) > max(14, len(key) * 2):
                    odd.append(f"long: {line}")
                if key.rstrip()[-1:] in ".:?" and text.rstrip()[-1:] not in ".:?\u3002\uff1a\uff1f\u061f\uff0e;\u037e)":
                    odd.append(f"end of the sentence: {line}")
    return wrong, odd


def languages():
    return json.loads((LOCALES / "languages.json").read_text(encoding="utf-8"))


def check(only):
    source = json.loads((LOCALES / "source.json").read_text(encoding="utf-8"))
    fresh = collect()
    stale = [k for k in fresh if k not in source] + [k for k in source if k not in fresh]
    if stale:
        print(f"locales/source.json is old ({len(stale)} texts differ, such as {stale[0]!r}): run collect")
    bad = bool(stale)
    for language in languages():
        name = language["id"]
        if name == "en" or (only and name not in only):
            continue
        file = LOCALES / f"{name}.json"
        if not file.exists():
            print(f"{name}: no file")
            bad = True
            continue
        wrong, odd = problems(name, source, json.loads(file.read_text(encoding="utf-8")))
        bad = bad or bool(wrong)
        print(f"{name}: {len(wrong)} wrong, {len(odd)} to look at")
        for line in wrong[:200 if only else 5] + (odd if only else []):
            print("  " + line)
    return 1 if bad else 0


# Which Noto Sans a language is cut from; and the words the system writes in a time, which no catalogue holds.
FONTS = {"ja": ("NotoSansJP", "\u5348\u524d\u5f8c\u6642\u5206\u79d2\u5e74\u6708\u65e5"), "ko": ("NotoSansKR", "\uc624\uc804\ud6c4\uc2dc\ubd84\ucd08\ub144\uc6d4\uc77c"),
         "zh-CN": ("NotoSansSC", "\u4e0a\u4e0b\u5348\u65f6\u5206\u79d2\u5e74\u6708\u65e5"), "zh-TW": ("NotoSansTC", "\u4e0a\u4e0b\u5348\u6642\u5206\u79d2\u5e74\u6708\u65e5"),
         "ar": ("NotoSansArabic", ""), "fa": ("NotoSansArabic", ""), "he": ("NotoSansHebrew", "")}


def fonts(folder):
    from fontTools import subset
    from fontTools.ttLib import TTFont
    from fontTools.varLib import instancer
    from fontTools.merge import Merger
    out = LOCALES / "fonts"
    out.mkdir(exist_ok=True)

    def cut(name, letters, target):
        font = TTFont(next(Path(folder).glob(name + "*.ttf")))
        axes = {a.axisTag for a in font["fvar"].axes}
        # Medium, the weight of the interface's running text; the bold sizes use it too.
        instancer.instantiateVariableFont(font, {"wght": 560, **({"wdth": 100} if "wdth" in axes else {})}, inplace=True)
        options = subset.Options(layout_features=[], hinting=False, name_IDs=[0, 1, 2, 13, 14], notdef_outline=True)
        cutter = subset.Subsetter(options)
        cutter.populate(unicodes=letters)
        cutter.subset(font)
        missing = letters - set(font.getBestCmap())
        if missing:
            raise SystemExit(f"{target}: {name} has no " + " ".join(f"U+{c:04X}" for c in sorted(missing)))
        for table in {"vhea", "vmtx", "VORG", "STAT", "meta"} & set(font.keys()):
            del font[table]
        # ImGui fits a font's ascent and descent into the size asked for, and these faces leave much more room there than
        # JetBrains Mono does: their letters would come out a third smaller.
        font["hhea"].ascent, font["hhea"].descent = round(0.8 * font["head"].unitsPerEm), -round(0.25 * font["head"].unitsPerEm)
        font["OS/2"].version = 4  # one version, or the fonts of the names cannot be joined
        font.save(target)

    def beyond(text, name):  # JetBrains Mono has the Latin, Greek and Cyrillic ones
        letters = {ord(c) for c in text if ord(c) >= 0x590 and not 0x1E00 <= ord(c) <= 0x2BFF}
        if name == "NotoSansArabic":  # drawn by their joined shapes (ui_script.h)
            letters |= {0x640, *range(0xFE80, 0xFEFD)} | {base + i for base in (0xFB56, 0xFB7A, 0xFB8E, 0xFB92, 0xFBFC) for i in range(4)} | {0xFB8A, 0xFB8B}
            letters |= {ord(c) for c in "\u0635\u0645\u0642\u0628"}
        return letters

    parts = {}
    for language in languages():
        if language["id"] not in FONTS:
            continue
        name, times = FONTS[language["id"]]
        words = LOCALES / f"{language['id']}.json"
        if words.exists():
            text = times + "".join(t for v in json.loads(words.read_text(encoding="utf-8")).values() for t in ([v] if isinstance(v, str) else v.values()))
            cut(name, beyond(text, name), out / f"{language['id']}.ttf")
        # The names in the list of languages are drawn whatever language is on.
        parts[name] = parts.get(name, "") + language["name"]
    with tempfile.TemporaryDirectory() as made:
        files = []
        for name, text in parts.items():
            files.append(Path(made) / f"{name}.ttf")
            letters = {ord(c) for c in text if ord(c) >= 0x590}
            cut(name, beyond(text, name) if name == "NotoSansArabic" else letters, files[-1])
        Merger().merge([str(f) for f in files]).save(out / "names.ttf")
    for file in sorted(out.glob("*.ttf")):
        print(f"{file.name}: {file.stat().st_size // 1024} KB, {len(TTFont(file).getBestCmap())} letters")
    return 0


DESKTOP = ROOT / "src/platform/linux/package/app.buffrx.BuffrX.desktop"
DESKTOP_LINE = re.compile(r"^(Name|GenericName|Comment)=(?!BuffrX$)(.+)$", re.M)


def desktop(files):
    words = {l["id"].replace("-", "_"): json.loads((LOCALES / f"{l['id']}.json").read_text(encoding="utf-8"))
             for l in languages() if l["id"] != "en" and (LOCALES / f"{l['id']}.json").exists()}
    for file in map(Path, files):
        def lines(m):
            return "\n".join([m[0]] + [f"{m[1]}[{tag}]={text[m[2]]}" for tag, text in words.items() if isinstance(text.get(m[2]), str)])
        file.write_text(DESKTOP_LINE.sub(lines, file.read_text(encoding="utf-8")), encoding="utf-8", newline="\n")
    return 0


def main(args):
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
    what = args[0] if args else ""
    if what == "pseudo":
        source = json.loads((LOCALES / "source.json").read_text(encoding="utf-8"))
        write_json(LOCALES / "xx.json", {k: {"one": pseudo(v["one"]), "other": pseudo(k)} if "one" in v else pseudo(k) for k, v in source.items()})
        return 0
    if what == "collect":
        texts = collect()
        write_json(LOCALES / "source.json", texts)
        write_json(LOCALES / "messages.json", [k for k, v in texts.items() if v.get("message") and "{" in k])
        print(f"{len(texts)} texts, {sum('one' in v for v in texts.values())} with a count, {sum('message' in v for v in texts.values())} engine sentences")
        return 0
    if what == "check":
        return check(args[1:])
    if what == "fonts" and len(args) == 2:
        return fonts(args[1])
    if what == "desktop" and len(args) > 1:
        return desktop(args[1:])
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
