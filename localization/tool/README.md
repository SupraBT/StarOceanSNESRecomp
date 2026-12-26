# Canon extractor tool

`extract_complete_canon.py` is a single self-contained Python 3 file
(standard library only). It extracts the complete text canon of
**Star Ocean** (Super Famicom, Japan) from your own ROM.

## Usage

Put `extract_complete_canon.py` next to your Star Ocean (Japan) ROM
(`.sfc`/`.smc`), in any folder, and run:

```sh
python extract_complete_canon.py
```

It writes, in that same folder:

- `unified_canon.json` — source of truth (source, `raw_hex`, segments)
- `translation_template.json` — the file to translate
- `extraction_report.txt` — counts by category

Expected with the known Japanese ROM: **5,823 entries**.

Optional arguments:

```sh
python extract_complete_canon.py [ROM] [--output DIR] [--extended]
```

See [`../README.md`](../README.md) for the full translation workflow:
translate `translation_template.json` first (it starts with an
`_agent_prompt` for translators/agents), then merge it into
`unified_canon.json` by `id`. Never translate the canon directly, and
never commit the ROM or the generated files.
