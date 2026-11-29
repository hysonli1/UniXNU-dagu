# UniXNU menu layout on the dagu panel

> **文档定位**：UniXNU 菜单布局（1600×2560 portrait, scale 5）。**当前状态见 `_work/modules/uefi/status.md`**；日期/环境以文中标注为准（旧文档可能来自旧机器环境）。

Measured on the tablet: 1600 x 2560 portrait, scale 5. This note records how the
boot menu decides how many entries to show, what the real numbers are, and what to
change when the list grows.

## 0. Document status (corrected 2026-11-18)

Two values this note used to call "current settings" are **not in the official tree**:

| Old claim | What the source actually says |
| --- | --- |
| `Top = Ui->Height / 28` | `Ui.c:495` is `Top = Ui->Height / 20` |
| logo cap `Ui->Height / 8` | `Ui.c:514` is `Ui->Height / 4` |

Evidence: `git -C UniXNU rev-parse HEAD` and `origin/main` are both `630b85a`,
`git -C UniXNU status` is empty, and the two lines above are the current source.
The `/28` and `/8` numbers came from a local experiment that was never committed
(the note itself was committed as docs only, `892b9da`). Treat the source as the
only authority; re-read `Ui.c` before quoting a number from this file.

Consequence, and the reason this note was rewritten: **with the code as shipped and
four menu entries, the fourth card (Tools) is not drawn.** See section 3.

## 1. Which code path runs

There are two layout routines and they are easy to confuse:

| Path | Function | Used when |
| --- | --- | --- |
| Portrait | `DrawFramePortrait()` in `Ui.c` | **this board** (height > width) |
| Landscape | the tail of `UniXNUUiDrawFrame()` | landscape panels only |

Changing `Ui->RowHeight` in the landscape tail has no effect here. That mistake cost a
cycle: the menu still showed three entries afterwards.

## 2. The arithmetic

From `DrawFramePortrait()` (`Ui.c:449`), with `UNIXNU_GLYPH_HEIGHT = 19`
(`Internal.h:491`), `FooterScale = Scale > 1 ? Scale - 1 : 1` (`Ui.c:326`),
`STATUS_LINES 3` (`Ui.c:30`), `PORTRAIT_STATUS_ROWS 2` (`Ui.c:221`),
`FooterPitch = Fch + Fch / 3` (`Ui.c:335`):

~~~c
Ch         = UNIXNU_GLYPH_HEIGHT * Ui->Scale;          // 19 * scale
Fch        = UNIXNU_GLYPH_HEIGHT * FooterScale(Ui);    // 19 * (scale - 1)
Pad        = Ch / 2;                                   // Ui.c:490
CardHeight = Ch + Fch + 2 * Pad;
Pitch      = CardHeight + Ui->Scale * 3;
Top        = Ui->Height / 20;                          // Ui.c:495
ListBottom = Ui->FooterTop - Fch * 2;
HeaderH    = PortraitHeader(Ui, Config, FALSE, 0, 0);  // header without the logo
MaxRows     = (ListBottom - Top - HeaderH - Ch) / Pitch;
VisibleRows = MIN(Config->EntryCount, MAX(MaxRows, 1));
MenuTop     = ListBottom - VisibleRows * Pitch + Ui->Scale * 3;
~~~

Anything past `VisibleRows` is simply not drawn. There is no scrolling: the extra
entries are unreachable from the screen, although the number keys still select them.

## 3. Current failure: the fourth entry is dropped

Panel 1600 x 2560, automatic `scale = MAX(1, Width / 270) = 5`:

| Quantity | Value | Note |
| --- | --- | --- |
| `Ch` | 95 px | text line height |
| `Fch` | 76 px | footer text line height (scale 4) |
| `Pad` | 47 px | `Ch / 2` |
| `CardHeight` | 265 px | one menu card |
| `Pitch` | **280 px** | card plus gap, the cost of one entry |
| `Top` | **128 px** | `Height / 20` |
| `hdr` | 409 px | measured header height at scale 5 |
| `listbottom` | 1722 px | measured, above the status footer |

~~~
MaxRows = (1722 - 128 - 409 - 95) / 280 = 3      // integer division
~~~

With four configured entries (`xnu`, `reset`, `shutdown`, `tools`), `VisibleRows = 3`
and the Tools card never reaches the screen. The gap is 30 px: the old note recorded
that `Top = Height / 28` freed 37 px and made the fifth-row boundary cross 4 — that
build was a local experiment, which is why the symptom is back.

The `LAYOUT scale=… maxrows=… vis=…` line quoted by earlier revisions of this note
**does not exist in the shipped code** (no such print in `Ui.c`). Verification is by
counting cards on the panel until someone adds the print upstream.

## 4. Fix without touching the official tree: `[ui] scale`

`unixnu.toml` carries a `[ui]` section (`docs/reference/boot-configuration.md`):
`title`, `scale`, `logo`, `layout`, `portrait_below`, `console`. `scale = 0` means
automatic.

Dropping the scale to 4 shrinks every card, so four entries fit and the list is also
narrower:

| Quantity | scale 5 | scale 4 |
| --- | --- | --- |
| `Ch` | 95 | 76 |
| `Fch` | 76 | 57 |
| `Pad` | 47 | 38 |
| `CardHeight` | 265 | 209 |
| `Pitch` | 280 | 221 |

`Top` stays `Height / 20 = 128`; the header and footer shrink with the glyphs. The
exact `MaxRows` at scale 4 depends on the measured `HeaderH` / `FooterTop` for that
build, so confirm by counting the four cards, not by arithmetic alone.

**The payload step does not write `[ui]`.** `payload.py` emits only
`version`, `[boot]`, `[kits]` and the entries, so a board that needs a non-default
scale has two options:

1. Inject the section into the packed payload, then re-run `bootimg`:

   ~~~sh
   mtype -i payload/payload.img ::/EFI/UniXNU/unixnu.toml > /tmp/unixnu.toml
   printf '\n[ui]\nscale = 4\n' >> /tmp/unixnu.toml
   mcopy -o -i payload/payload.img /tmp/unixnu.toml ::/EFI/UniXNU/unixnu.toml
   ./unixnu bootimg
   ~~~

   Do this after every payload rebuild; the FAT image is regenerated each time.
   This is automated: `scripts/inject-menu-ui.py` (2026-11-18) performs the injection
   with a FAT read-back check, and `scripts/build-boot.sh` runs it after every payload
   build so a rebuild cannot silently drop the fourth card.

2. Get `[ui]` support (or a smaller default pitch) upstream, or add a device-side
   post-processing step that performs the injection reproducibly.

Test image built this way (2026-11-18): `boot-ui4.img`, sha256
`4a0f5105ab9544dd578304f6115b942462cb9aff75c955c264137abbf75dc86a`.

## 5. Where more space can come from

One more entry costs one `Pitch` (280 px at scale 5).

| Change | Where | Saves | Needs code |
| --- | --- | --- | --- |
| `scale = 4` | `[ui] scale` in `unixnu.toml` | 59 px per entry (280 → 221) | no |
| `Top = Height / N` with larger N | `DrawFramePortrait` | 37 px from 20 to 28, 55 px at 40 | yes |
| Smaller `Pad` | `Pad = Ch / N` | 32 px going from `Ch/2` to `Ch/3` | yes |
| Drop the logo | `[ui] logo = false` | QR region only; **does not raise `MaxRows`** | no |
| Trim the header | the version and source lines in `PortraitHeader` | ~76 px per line at scale 5 | yes |
| Fewer status rows | `STATUS_LINES`, `PORTRAIT_STATUS_ROWS` | ~101 px per row (`FooterPitch`) | yes |

Two traps:

1. **Do not shrink the card below 1.5 characters.** The number badge is a fixed
   `Badge = Ch * 3 / 2` and is drawn centred in the card. A card shorter than that makes
   the badge, the title and the type line overlap. That is what happened when `Pad` was
   reduced without touching the badge.
2. **The logo does not affect `MaxRows`.** `HeaderH` is computed with the logo argument
   set to 0 (`PortraitHeader(Ui, Config, FALSE, 0, 0)`), so shrinking or dropping the
   logo frees room for the QR region but never for extra cards.

Past five or six entries, stop tuning pixels and add scrolling: `MenuTop` already
follows `VisibleRows`, so a scroll offset plus clamped drawing is the honest fix.

## 6. Change log

| Date | Change |
| --- | --- |
| 2026-11-18 | Corrected `Top` and logo cap to the values in the shipped source; documented that the fourth card is currently dropped; added the `[ui] scale` path and the payload injection procedure; marked the old `LAYOUT` diagnostic block as unavailable in the shipped build |
