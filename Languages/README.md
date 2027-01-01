# Languages

One file per language. The game lists every `*.txt` in this folder, pick one in Settings > Gameplay > Language.

## Add a language

1. Copy `English.txt`, name the copy after the language (`German.txt`).
2. Set `name` to what the language calls itself, it is what the menu shows. Set `code` to its language code (`de`,
   `pt-BR`): a first start picks the file that matches the language of the system.
3. Change the second string of each `text` line. The first one is the key, leave it as it is.

```
language 1
name "Deutsch"
code "de"

text "Inventory full" "Inventar voll"
```

- A line that is missing or `""` stays English.
- Keep `%s`, `%u`, `%.1f` and the like, in the same order. `%%` is a percent sign. A line with other ones is skipped
  and reported in the log.
- Keep `{words}`, `[keys]` and `<buttons>` as they are. In `{b Damage:}` translate only the word after `b`.
- Write a quote as `\"`, a backslash as `\\`. `#` starts a comment line. Save as UTF-8.
- Selecting the language again reads the file again, no restart needed.

The folder is part of a published game (`Web/assets.txt`, `Build/Publish.py`).

## Fonts

A language needs a font that has its letters: add it to `g_SlugFallbackFontPaths` (`Source/UI/Slug.c`) and, to ship it, to
`Web/assets.txt`. There are `SLUG_MAX_FALLBACK_FONTS` slots. Bengali has no font yet.

- Arabic letters are joined and put right to left when drawn (`SlugVisualText`). Write the file in normal typing order.
  The menus themselves are not mirrored.
- Hindi is shaped when drawn (`SlugShapeLine`).
- Chinese and Japanese use Noto Sans SC and JP. A character both have takes the Chinese shape.

## New text in the code

Write it in English. Text drawn by the game's `Text`, `Button`, `KeyPrompt_Text`, `Message_Push` and `Fmt` is looked up
by itself. Wrap formats of `SDL_snprintf` and words put into another string in `Tr()` (`Include/Language.h`), then add
the line to every file here.
