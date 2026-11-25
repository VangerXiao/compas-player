# CN_Enhanced network and index notes

## GitHub proxy fallback chain

`/usr/data/.compas/github_mirror.txt` selects the preferred route. The HTTP
client mirrors Shelf's fallback chain: preferred route first, then healthy
mainland mirrors, then direct. Candidates are deduplicated and retried on
transport/403/429/5xx failures (and on non-2xx downloads).

| Config value | Primary route | Fallback order |
| --- | --- | --- |
| absent / `gh-proxy.org` | gh-proxy.org prefix | gh-proxy.org -> fastly.jsdelivr.net -> cdn.jsdelivr.net -> direct |
| `fastly.jsdelivr.net` | fastly jsDelivr (raw only) | gh-proxy.org -> fastly -> cdn -> direct |
| `cdn.jsdelivr.net` | jsDelivr (raw only) | gh-proxy.org -> fastly -> cdn -> direct |
| `off` / `none` / `direct` | direct | gh-proxy.org -> fastly -> cdn -> direct |
| `https://...` | custom prefix | custom -> gh-proxy.org -> fastly -> cdn -> direct |

jsDelivr is only used for `raw.githubusercontent.com` (rewritten to
`https://<host>/gh/<user>/<repo>@<branch><path>`); GitHub release/API hosts use
prefix proxies. Non-GitHub URLs are never rewritten.

## IPv4-only DNS: keep

The `AF_INET`-only resolver is independent of the proxy chain. On R1, musl's
`AF_UNSPEC` path waited the full 5 s retry budget when the local resolver
rejected AAAA queries, even though A answered in ~100 ms; direct and proxy
hostnames go through the same resolver. R1/R3II have no IPv6 connectivity, so
the IPv4-only path stays.

## Font

CN_Enhanced no longer replaces the large CJK font. The card rootfs keeps the
stock Compas `chinese.ttf` (2.7 MB); pinyin search/collation does not depend on
the font.

## Tagcache format

v13 = upstream v10 + CN pinyin-order index. It is above upstream v10 and the
old CN v12; existing v10/v12 stores are rebuilt on first run.
