# UniXNU menu layout on the dagu panel

Measured on the tablet: 1600 x 2560 portrait, scale 5. This note records how the
boot menu decides how many entries to show, what the real numbers are, and what to
change when the list grows.

## Which code path runs

There are two layout routines and they are easy to confuse:

| Path | Function | Used when |
| --- | --- | --- |
| Portrait | `DrawFramePortrait()` in `Ui.c` | **this board** (height > width) |
| Landscape | the tail of `UniXNUUiDrawFrame()` | landscape panels only |

Changing `Ui->RowHeight` in the landscape tail has no effect here. That mistake cost a
cycle: the menu still showed three entries afterwards.

## The arithmetic

From `DrawFramePortrait()`:

~~~c
Ch         = UNIXNU_GLYPH_HEIGHT * Ui->Scale;          // 19 * scale
Fch        = UNIXNU_GLYPH_HEIGHT * FooterScale(Ui);    // 19 * (scale - 1)
Pad        = Ch / 2;
CardHeight = Ch + Fch + 2 * Pad;
Pitch      = CardHeight + Ui->Scale * 3;
Top        = Ui->Height / 28;
ListBottom = Ui->FooterTop - Fch * 2;
HeaderH    = PortraitHeader(Ui, Config, FALSE, 0, 0);  // header without the logo

MaxRows     = (ListBottom - Top - HeaderH - Ch) / Pitch;
VisibleRows = MIN(Config->EntryCount, MAX(MaxRows, 1));
MenuTop     = ListBottom - VisibleRows * Pitch + Ui->Scale * 3;
~~~

Anything past `VisibleRows` is simply not drawn. There is no scrolling: the extra
entries are unreachable from the screen, although the number keys still select them.

## Measured values

From the diagnostic line this build printed while the menu was up:

~~~
LAYOUT scale=5 Ch=95 Fch=76 card=265 pitch=280 top=121 hdr=409 listbottom=1722 maxrows=4 vis=4 entrycount=4
~~~

| Quantity | Value | Note |
| --- | --- | --- |
| `scale` | 5 | `MAX(1, Width / 270)` |
| `Ch` | 95 px | text line height |
| `Fch` | 76 px | footer text line height |
| `CardHeight` | 265 px | one menu card |
| `Pitch` | **280 px** | card plus gap, the cost of one entry |
| `hdr` | **409 px** | title, rule, version and source lines |
| `listbottom` | 1722 px | above the status footer |
| `top` | 121 px | was 128 with `Height / 20` |
| `maxrows` | **4** | `(1722 - 121 - 409 - 95) / 280 = 3.92` |

The first four-entry configuration failed by 30 px: `(1722 - 128 - 409 - 95) / 280 =
3.89`, so the fourth card was dropped even though it was configured. Changing `Top`
from `Height / 20` to `Height / 28` freed 37 px and the list fitted.

## Adding more entries

One more entry costs **280 px**. The places that space can come from:

| Change | Where | Saves |
| --- | --- | --- |
| `Top = Height / N`, larger N | `DrawFramePortrait` | 37 px from 20 to 28, 55 px at 40 |
| Smaller `Pad` | `Pad = Ch / N` | 32 px going from `Ch/2` to `Ch/3` |
| Drop the logo | `Config->ShowLogo`, `ui.show_logo` | up to ~320 px |
| Trim the header | the version and source lines in `PortraitHeader` | ~76 px per line |
| Fewer status rows | `STATUS_LINES`, `PORTRAIT_STATUS_ROWS` | ~76 px per row |

Two traps:

1. **Do not shrink the card below 1.5 characters.** The number badge is a fixed
   `Badge = Ch * 3 / 2` and is drawn centred in the card. A card shorter than that makes
   the badge, the title and the type line overlap. That is what happened when `Pad` was
   reduced without touching the badge.
2. **The logo does not affect `MaxRows`.** `HeaderH` is computed with the logo argument
   set to 0, so shrinking the logo frees room for the QR region but not for extra cards.

Past five or six entries, stop tuning pixels and add scrolling: `MenuTop` already
follows `VisibleRows`, so a scroll offset plus clamped drawing is the honest fix.

## Current settings for this board

| Setting | Value |
| --- | --- |
| `Top` | `Ui->Height / 28` |
| `Pad` | `Ch / 2` (original) |
| logo cap | `Ui->Height / 8` (was `/ 4`, which took ~640 px) |
| visible entries | 4 |
