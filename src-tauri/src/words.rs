//! The person's language, for the few words this process says itself and for the page it opens. The engine names the file
//! (`--language <folder>/<id>.json`); without one everything stays English. How it works: locales/README.md.
use std::collections::HashMap;
use std::path::Path;
use std::sync::OnceLock;

struct Words {
    texts: HashMap<String, String>,
    script: String,
}

static WORDS: OnceLock<Words> = OnceLock::new();

fn read(file: &Path) -> Option<Words> {
    let id = file.file_stem()?.to_str()?;
    let words: serde_json::Value = serde_json::from_slice(&std::fs::read(file).ok()?).ok()?;
    let languages: serde_json::Value = serde_json::from_slice(&std::fs::read(file.with_file_name("languages.json")).ok()?).ok()?;
    let about = languages.as_array()?.iter().find(|language| language["id"] == id)?;
    let about = serde_json::json!({"id": id, "rtl": about["rtl"] == true, "decimal": about["decimal"].as_str().unwrap_or(".")});
    let messages: serde_json::Value =
        std::fs::read(file.with_file_name("messages.json")).ok().and_then(|text| serde_json::from_slice(&text).ok()).unwrap_or_else(|| serde_json::json!([]));
    // ui/src/lib/l10n.ts reads it; l10n::page_script (src/shared/l10n.h) writes the same for the panel's page.
    let script = format!("window.__BUFFRX_LANGUAGE={{about:{about},words:{words},messages:{messages}}};");
    let texts = words.as_object()?.iter().filter_map(|(key, text)| Some((key.clone(), text.as_str()?.to_string()))).collect();
    Some(Words { texts, script })
}

/// Once, before any window. A file that cannot be read leaves the interface in English.
pub fn open(file: &str) {
    if let Some(words) = read(Path::new(file)) {
        let _ = WORDS.set(words);
    }
}

/// The text in the person's language, or the English one it is known by.
pub fn tr(english: &str) -> String {
    WORDS.get().and_then(|words| words.texts.get(english)).filter(|text| !text.is_empty()).cloned().unwrap_or_else(|| english.to_string())
}

/// What a page runs before anything else of its own.
pub fn script() -> &'static str {
    WORDS.get().map_or("", |words| &words.script)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_language_file_gives_the_page_its_words() {
        let folder = std::env::temp_dir().join(format!("buffrx-words-{}", std::process::id()));
        std::fs::create_dir_all(&folder).unwrap();
        std::fs::write(folder.join("languages.json"), r#"[{"id":"ar","rtl":true,"decimal":","}]"#).unwrap();
        std::fs::write(folder.join("messages.json"), r#"["{n} left"]"#).unwrap();
        std::fs::write(folder.join("ar.json"), r#"{"Save":"حفظ","{n} clips":{"one":"a","other":"b"}}"#).unwrap();
        let words = read(&folder.join("ar.json")).unwrap();
        assert_eq!(words.texts["Save"], "حفظ");
        assert!(words.script.contains(r#""rtl":true"#) && words.script.contains(r#"messages:["{n} left"]"#));
        assert!(read(&folder.join("de.json")).is_none(), "no such file: English");
        let _ = std::fs::remove_dir_all(&folder);
    }

    #[test]
    fn without_a_language_a_text_is_itself() {
        assert_eq!(tr("Choose files"), "Choose files");
    }
}
