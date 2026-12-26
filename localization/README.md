# Localization

Tools and instructions for translating **Star Ocean** (Super Famicom, Japan)
into other languages.

This folder does **not** contain the game ROM or the extracted Japanese
script. Each translator extracts the text from their own ROM with the tool
in [`tool/`](tool/), translates the generated template, and merges the result
back into the generated canon by stable entry ID.

## Quick start

1. Copy [`tool/extract_complete_canon.py`](tool/extract_complete_canon.py)
   into any folder, next to your Star Ocean (Japan) ROM (`.sfc` or `.smc`).
   The script and the ROM only need to be in the same folder.
2. Run it with Python 3 (standard library only, nothing to install):

   ```sh
   python extract_complete_canon.py
   ```

   On Windows, from that folder in PowerShell:

   ```powershell
   python .\extract_complete_canon.py
   ```

3. It writes three files in that same folder:

   | File | Purpose |
   | --- | --- |
   | `unified_canon.json` | Source of truth: Japanese source text, `raw_hex`, segments and ROM traceability for every entry. |
   | `translation_template.json` | The file translators and agents fill in. |
   | `extraction_report.txt` | Entry counts by category. |

With the known Japanese ROM the expected result is **5,823 entries**.

## How translation works

Translate the template first, then merge it into the canon:

1. Give `translation_template.json` to a translator or an AI agent and state
   the target language. Both generated JSON files start with an
   `_agent_prompt` at the very top with the full instructions: translate
   every entry, preserve every `id` and marker, keep a consistent glossary,
   validate the result, and then merge.
2. Merge the finished template into `unified_canon.json` by `id`: copy only
   `translation` (and `translated_name` for NPC dialogue), plus the
   `characters` and `npc_names` translations. Change nothing else.
3. The merged `unified_canon.json` is the final deliverable. Keep the filled
   template as the translator-facing copy.

Never translate `unified_canon.json` directly: its source text, `raw_hex`,
segments and traceability must stay unchanged so the recompilation can match
every translation back to the ROM.

## Markers

Everything generated is in English: file names, fields, categories and
markers. Only the extracted Japanese source text itself stays Japanese.
Preserve these markers exactly in translations:

- `{speaker:N}` — dialogue speaker (character ID)
- `{npc_speaker:NAME}` — NPC speaker name
- `{name:N:NAME}` — inserted character name
- `{end}` — end of text
- `{line_break}` — forced line break inside the box
- `{pause:xx}` — pause / text speed
- `{color:xx}` — colour / highlight change

## Options

```sh
python extract_complete_canon.py [ROM] [--output DIR] [--extended]
```

- `ROM` — optional path to the ROM. Without it, the tool looks for a
  `.sfc`/`.smc` file next to the script.
- `--output DIR` — write the generated files to `DIR` instead of next to
  the script.
- `--extended` — also capture the remaining readable remainder classes.
  The default output is the verified 5,823-entry canon.

## What not to commit

Do not commit the ROM, `unified_canon.json`, `translation_template.json` or
`extraction_report.txt` to this repository: they contain the game's
extracted text. The `.gitignore` in this folder already excludes them.
Share the tool and your finished translation, not the extracted script.
