# Justified text, explained

Xerif lays out your book's text to fill the full width of the page — that's
**justified** text, and it's the default. This page explains how Xerif keeps
justified text comfortable to read, and why an occasional line may not reach
the right edge.

## Why gaps can appear

A justified line spreads the leftover space on a line out between its words.
Usually a line has many words, so each gap only grows a tiny bit — you never
notice.

But sometimes a line holds only a couple of words (short sentences, lines
before a paragraph break). Spreading all that leftover space between just
one or two gaps makes each gap enormous, and the text becomes hard to read.

## What Xerif does about it

Two rules keep justified text readable:

1. **Short lines stay ragged.** If a line has fewer than three word gaps to
   spread the space into, Xerif leaves it alone — exactly like the last line
   of a paragraph, which never justifies in normal typography. A two-word
   line simply ends where it ends.

2. **Gaps are capped.** When a line *is* justified, no single space ever
   grows wider than twice a normal space width. Whatever room is left over
   stays at the line's edge instead of being forced between the words.

So a line never balloons into big empty stretches between words — at worst,
it stops a little short of the right margin. That's the trade: even spacing
that's slightly narrower, instead of even spacing that's wildly wide.

## When does this take effect?

The behavior ships with the firmware that adds it. Books already on your
device re-layout once on their next open (their cached page layout is
refreshed automatically), and from then on pages turn at the usual speed.

## Want it even tighter?

Turning on **Hyphenation** (Settings › Reader) splits long words at line
ends, so lines pack more words per line — fewer sparse lines, and even
smoother justified text.
