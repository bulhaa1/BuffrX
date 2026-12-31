# Languages

English is in the source code. Each other language is one file here, `<id>.json`, with the English text as the key:

```json
"Save clip": "Clip speichern",
"{n} clips": {"one": "{n} Clip", "other": "{n} Clips"}
```

A text with no translation is shown in English, so nothing is ever empty.

## Fix a translation

Change it in `<id>.json` and run `py -I tools/l10n.py check <id>`. Keep what stands in braces, the line breaks and the names. The interface
draws capitals by itself: write normal sentence case. Short labels have little room, so keep them about as long as the English.

## Add a text to the interface

Write it in English through one of these, in C++ (`src/shared/l10n.h`) and on the pages (`ui/src/lib/l10n.ts`) alike:

| Call | For |
| :--- | :--- |
| `tr("Save clip")` | a fixed text |
| `trf("Keeping {length}", ...)` | a sentence with values in it. Never build a sentence out of pieces |
| `trn("{n} clip", "{n} clips", n)` | a sentence with a count |
| `tr_message(error)`, `trMessage(error)` | English the engine made: an error or a notice |
| `N_("Save clip")` | C++ tables: marks the text, and `tr()` it where it is drawn |
| `words::tr("Choose files")` | the window shell (`src-tauri/src/words.rs`) |

Then run `py -I tools/l10n.py collect` and add the text to each language. A test fails while one is missing.

What goes over the pipe, into a log, into a file name or onto the disk stays English. Never compare a text that is shown.

## Add a language

1. Add it to `languages.json`: its id (the file's name), its name in its own language, its flag, its decimal mark, and `rtl` when it reads from right to left.
2. Put its flag in `flags/` and its texts in `<id>.json`. If its plural forms are new, add them to `plural_category` in `src/shared/l10n.h` and to `PLURALS`
   in `tools/l10n.py`.
3. Letters JetBrains Mono does not have need a font: add a line to `FONTS` in `tools/l10n.py` and run `py tools/l10n.py fonts <folder with Noto Sans>`.
   Run it too when a Chinese, Japanese or Korean text changes: each font holds only the letters its texts use. A test fails when one is missing.

Hindi, Bengali, Tamil, Thai and Urdu are not here yet: the panel cannot join their letters.

## Files

| File | What |
| :--- | :--- |
| `languages.json` | the list of languages |
| `source.json` | every English text and where it stands; made by `collect`, not shipped |
| `messages.json` | the engine's sentences with values in them; made by `collect` |
| `<id>.json` | a language |
| `flags/`, `fonts/` | their licences are beside them |
