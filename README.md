# browse

A text-mode web browser for the TI-84 Plus CE, built on lwIP-CE. It fetches
pages over HTTP or HTTPS (TLS 1.3) and shows their text, with headings,
links, code and quotes in different colours. The page draws while it is still
downloading.

Requires lwIP-CE installed on the calculator (`lwip.8xv`, and `lwIPCERT.8xv`
for HTTPS) and a network connection: a USB Ethernet adapter, or the ACM
bridge.

## Build

```sh
make            # bin/BROWSE.8xp
make host-test  # parser/HTTP/URL tests on the host, no calculator needed
```

Build-time options:

| Variable | Default | Meaning |
| --- | --- | --- |
| `BROWSE_HOME` | `http://info.cern.ch/` | URL offered the first time (afterwards the last URL is saved in `BROWSCFG`) |
| `BROWSE_PAGE_INITIAL` | `4096` | Starting size of the content buffer, in bytes |
| `BROWSE_PAGE_MAX` | `61440` | Largest the content buffer may grow; longer pages are cut off |
| `BROWSE_RANGE_SIZE` | `4096` | Size of each piece requested with HTTP `Range` |

## Controls

URL screen:

- Type the address. `Alpha` cycles abc / ABC / 123; `X,T,θ,n` makes the next letter a capital.
- `Y=` types `https://`, `Window` `http://`, `Zoom` `www.`, `Trace` `.com`, `Graph` `/`.
- `Enter` opens the page. With no scheme, `http://` is assumed.
- `Vars` cycles through the last 5 pages that loaded, newest first (saved in `BROWSCFG`).
- `Clear` erases the address; press it again on an empty address to quit.

On a page:

- `Up`/`Down` scroll a line; `Left`/`Right` scroll a screen.
- `Graph` selects the next link on screen, `Y=` the previous one. The
  selected link is shown inverted. When there are no more links on screen in
  that direction, the page scrolls a screen instead.
- `Enter` follows the selected link. With no link selected, it returns to the
  URL screen.
- `Del` goes back to the previous page (the last 4 are remembered).
- `Clear` stops a page that is loading, otherwise unselects the link,
  otherwise returns to the URL screen.
- `Stat` toggles the lwIP memory overlay.

The status bar shows the page title, `TLS` or `TCP`, and the load state:
`network`, `dns`, `connect`, `sent`, then the bytes received (and the page
size, once the server has said it: `4.0K/12.6K`). When the page is
done it shows the size, `HTTP 404` and the like for error pages, or
`cut at …` if the page was bigger than `BROWSE_PAGE_MAX`.

## How a page is processed

```
socket ──► HTTP reader ──► HTML tokenizer ──► content buffer ──► layout ──► screen
           (http.c)        (html.c)                              (page.c)
```

### Fetching in pieces

Pages are requested in 4 KiB pieces with HTTP `Range` (`BROWSE_RANGE_SIZE`),
over one kept-alive connection. Over HTTPS this is what makes a page appear
as it loads: TLS can only release a record once all of it has arrived, and
many servers send 16 KiB records, so a whole small page would otherwise
arrive at once. A 4 KiB reply can't be sent in bigger records than that.

How each reply is handled:

| Reply | What browse does |
| --- | --- |
| `206` to the first request | Remembers the page size from `Content-Range` and the `ETag` (or `Last-Modified`), then asks for the next piece |
| `206` to a later request | Appends it; asks for the next piece until the size is reached |
| `200` to the first request | The server ignores `Range`: the whole page comes in this reply |
| `200` to a later request | The page changed since the first piece (the validator was sent in `If-Range`), or the server stopped serving ranges: the page is cleared and redrawn from this full copy |
| `416` to a later request | Asked past the end (the size wasn't known): the page is complete |
| `416` to the first request | Fetched again without `Range` |
| `3xx` | Redirects are followed (first request only), up to 5 |
| anything else later | Stops, keeping what has arrived, with a message |

If the server closes the connection between pieces (`Connection: close`, or a
keep-alive timeout), browse reconnects and continues where it left off.

### Parsing

Nothing keeps the raw HTML. Each chunk read from the socket goes through the
HTTP reader (status line, headers, chunked transfer coding) and into the
tokenizer, which writes only what will be drawn into the **content
buffer**. The buffer is a RAM AppVar, `BRWSPAGE`, so pages use user memory
and leave the toolchain heap to lwIP and TLS (the two regions don't
overlap). It starts at `BROWSE_PAGE_INITIAL` bytes and doubles as needed, up
to `BROWSE_PAGE_MAX`, and is deleted on exit.

Each pass of the main loop advances every stage a little: read a few socket
chunks, lay out a few hundred bytes of new content into screen lines, and
repaint any visible lines that changed. Scrolling works while the page is
still loading.

### Tag categories

Every tag is in one of three categories:

| Category | What happens | Examples |
| --- | --- | --- |
| **render** | Text-level content we can draw. The tag may set a text style. | `p`, `h1`–`h6`, `span`, `a`, `b`, `em`, `code`, `pre`, `blockquote`, `li`, `td`, `br`, `hr` |
| **tree-enter** | Grouping only. We step into it and render its children. | `html`, `body`, `div`, `section`, `article`, `nav`, `ul`, `table`, `tr`, `form` |
| **ignore** | Can't be shown. The tag and everything inside it is skipped. | `script`, `style`, `svg`, `video`, `audio`, `iframe`, `canvas`, `select`, `button`, `img`, `input`, `meta` |

Attributes are skipped, with one exception: `href` on `<a>`, which makes
links work. Tags not in the table are treated as inline tree-enter, so
custom elements still show their text. The table, with each
tag's display and style, is in `src/html.c`.

### Inline and block spacing

Each tag also has a display id that sets the space around it:

| Display | Effect | Examples |
| --- | --- | --- |
| inline | flows with the surrounding text | `span`, `a`, `b`, `code`, `td` |
| line | starts on a new line, no extra space | `div`, `li`, `tr`, `dt`, `section` |
| para | new line plus one blank line of margin | `p`, `h1`–`h6`, `pre`, `ul`, `blockquote` |

This applies to tree-enter tags too: a `div` adds no content but still
starts a new line, so text from neighbouring `div`s doesn't run together.
Adjacent boundaries merge into the larger one, like CSS margin collapsing,
so `</p><div><p>` gives one blank line, not three.

### Content buffer format

The buffer holds printable ASCII plus these codes:

| Code | Meaning |
| --- | --- |
| `0x01` LINE | next text starts on a new line |
| `0x02` PARA | next text starts after a blank line |
| `0x03` BR | hard line break (`<br>`, or a newline inside `<pre>`) |
| `0x04` HR | horizontal rule |
| `0x05` STYLE *s* | text style for what follows (text, heading, link, code, quote, emphasis; high bit = preformatted) |
| `0x06` LINK *href* `0x00` | a link starts; its target follows, up to a NUL |
| `0x07` LINK_END | the link's text ends |

A link's record is written just before its first visible character, so
links with no text (icons) never appear and can't be selected. Links whose
target is a fragment (`#top`) or another scheme (`mailto:`, `javascript:`)
are shown as plain text.

The tokenizer collapses whitespace outside `<pre>`, decodes the common named
entities and all numeric ones, and folds UTF-8 to ASCII: accented Latin
letters lose their accents, curly quotes and dashes become `"` `'` `-`, and
anything else becomes `?`. The layout engine stores only where each screen
line starts (5 bytes per line); text is read back from the buffer when a line
is drawn.

## Limits

- Links are chosen from what's on screen, one key press at a time; there's
  no pointer.
- No images, CSS or JavaScript. Pages built by scripts show little or nothing.
- No compression: the request asks for `identity`, and a compressed reply is
  refused.
- HTTPS uses lwIP-CE's TLS 1.3 client, so servers that only offer TLS 1.2
  won't connect. The calculator's clock must be about right for certificate
  checks; SNTP sets it.
- Redirects are followed, up to 5.
- After a page finishes, its connection stays open for up to 20 seconds
  (`BROWSE_KEEPALIVE_MS`) if the server allows it. The next page on the same
  scheme, host and port goes out on it with no new TCP or TLS handshake. An
  open TLS connection holds about 20 KB of lwIP heap until it is dropped.
- A server that ignores `Range` sends the page in one reply, so over HTTPS it
  may still appear all at once.
- Pages are assumed to be UTF-8 (ASCII is fine). Bytes from other encodings
  show as `?`.
- Long pages are cut off at `BROWSE_PAGE_MAX` bytes of text, or sooner if
  free user RAM runs out. The line table (5 bytes per screen line) is still
  in the heap, so a very long page can also stop there.
