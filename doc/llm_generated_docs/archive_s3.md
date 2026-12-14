# Serving archive objects from S3

Every archive build (`BUILD_SLIDESCAPE_ARCHIVE=ON`) includes the S3 reader.
Choose the object store when starting the server. With no S3 base URL the
server reads the repository’s local objects.

Ingest supported source files into the repository normally. A loose Part 10
series can consist of several independently stored files. A stored ZIP can hold
the whole series in one object. Upload each owned source byte-for-byte under
its published `objects/sha256/HH/DIGEST` key, below the configured bucket prefix.
Verify its size and digest. The same range reader handles objects created by
single PUT or completed multipart upload. The archive currently stages, ingests
and regenerates shells from local files. Upload is an operator step.

The archive keeps SQLite, published shells and inline recipes local. The shell
identifies the object and the interval for each frame. Development references
continue to use their explicitly recorded external paths. DICOM Part 10 and
MRXS have archive providers. Serving another source format such as TIFF needs
a shell-producing provider for its tile layout and supported representations.

Provide `AWS_REGION`, `AWS_ACCESS_KEY_ID` and `AWS_SECRET_ACCESS_KEY` to the
service. Use a URL-encoded HTTPS bucket/prefix. The Exoscale trial uses:

```sh
export AWS_REGION=de-fra-1
slidescape_archive serve /srv/slidescape-s3-trial --port 8044 \
  --s3-base https://sos-de-fra-1.exo.io/slides-bucket/archive-trial
```

Add `--workers 4` to the serve command to run four concurrent request workers
with either storage backend. Automatic sizing starts one worker on a two-vCPU
node. Extra workers let one request progress while another waits for an object
read.
The archive uses the project’s Mbed TLS HTTP client, operating-system trust roots
and PSA HMAC-SHA256 to sign requests. It reuses idle connections across objects
and retries a GET once when a reused connection has closed. Reads require HTTP
206, one exact Content-Range (including object size), and the requested body size.
The response parser enforces that limit while copying into the frame buffer.
The shared stored Part 10 frame path combines adjacent ranges in requested order
in groups of up to eight, with a 1 MiB cap on combined reads. Out-of-order or
nonadjacent frames retain their requested order. External source formats and
generated representations continue through their existing frame providers.

Run `ctest -R slidescape_archive_s3` for the offline integration test. Its loopback
range store independently checks the signature, exercises separate loose objects
and a ZIP, counts requests and connections, simulates stale connections, and
rejects malformed or incomplete responses.

## Live Exoscale trial, 8 December 2026

The public IDC fixture (one study, one series, four instances) was ingested as
one 204,709,392-byte ZIP. A conditional PUT to the trial prefix succeeded. A
full GET matched the SQLite object size and SHA-256
`dfe64e0240daf19fd2eee347e70d60f205a2167e4c1cc75833eb7c8cf8a49512`.

On the node, `slidescape-archive-s3-trial.service` serves loopback port 8044.
Its mount namespace overlays the trial repository's objects directory with an
empty read-only filesystem. The local ZIP remains available to the operator.
Compared with the baseline service on port 8043, 11 QIDO/metadata responses and
10 sampled frame payloads across the four instances matched. The Mac viewer
opened all three pyramid instances through the tunnel and submitted its first
tile upload. This verifies stored ZIP range retrieval on SOS. Upload was manual.

For an operator comparison over SSH, forward the loopback endpoint with

```sh
ssh -N -L 127.0.0.1:18044:127.0.0.1:8044 slidescape-archive
```

## Opening the HTTPS trial

In Slidescape, use **File → Open URI** and enter
`https://archive.ectopiclabs.com/dicom-web` to browse the trial. A pasted
HTTPS series URL opens the slide directly. Supply your assigned viewer
username and password when prompted.

Caddy accepts authenticated GET requests under `/dicom-web` and forwards
them to the archive on loopback port 8044. It obtains and renews the public
certificate using the TLS-ALPN challenge on TCP 443. Caddy and the four-worker
S3 trial start at boot. The release deployed on 9 December 2026 is `431b6b3`.

### Web catalog and desktop links

Open [the trial catalog](https://archive.ectopiclabs.com/) with the same viewer
login. Select a case, then a slide. Bookmark or share the HTTPS slide page.
**Open in Slidescape** hands its series to the installed viewer. With the
trial's HTTP Basic authentication, enter your archive login once in the
viewer as well. Subsequent links reuse that login until you quit Slidescape. **Copy DICOMweb URL** copies the HTTPS series
URL for **File → Open URI**, including in viewers built before catalog links.

The catalog reads paginated QIDO results from the same origin. A case is a
DICOM study and a slide is a series. Its detail page lists the indexed image
types, matrix sizes and frame counts. It only requests index data while
browsing. No S3 credentials or storage paths reach the browser.

The desktop link format is
`slidescape://HOST[:PORT]/dicom-web/studies/STUDY_UID/series/SERIES_UID`.
Slidescape resolves the link to an HTTPS series URL. Browsing in the viewer,
pasting a series URL and opening a catalog link share the same DICOMweb
sign-in dialog. The viewer remembers successful credentials in process memory
for that scheme, host, port and archive root. The first link to a new archive
starts anonymously and a challenge displays its destination before sign-in.
On macOS open the rebuilt app bundle once. On Windows run the rebuilt viewer
from its installed location. On Linux run the generated
`./install_desktop_file.sh` from the directory containing the built viewer.

The catalog needs three static files from `resources/archive_catalog/`:
`index.html`, `catalog.css` and `catalog.js`. For the trial, install these
in a release directory and point `/srv/slidescape-catalog/current` at it.
Install `catalog.caddy` as `/etc/caddy/slidescape-catalog.caddy` and import it
in the site's routes alongside the existing DICOMweb handle. It uses the same
authentication snippet and serves only the catalog entry point and its two
assets. Validate the complete Caddyfile before reloading Caddy.

## Initial libcurl trial benchmark, 8 December 2026

The macOS RelWithDebInfo viewer replayed a diagonal pan across the IDC slide at
native resolution on a 3456 × 2102 viewport. The camera started at (3200, 4600)
µm, then advanced (42, 8) µm every 100 ms for 120 steps. The first step was at
4.1 s after the replay wait. Measurements below cover the 11.9 s between the
first and last steps. The viewer held the final position for seven seconds.

Both endpoints used the same archive executable, SQLite repository, shells and
204,709,392-byte stored ZIP. A temporary service mounted a copy of the object
read-only from the attached ext4 volume. The S3 service fetched from Exoscale SOS
in de-fra-1. Runs used fresh viewer processes in block, S3, S3, block order on
the same SSH route. The host page cache was warm. No cache eviction was attempted.

| Metric | Block run 1 | S3 run 1 | S3 run 2 | Block run 2 |
| --- | ---: | ---: | ---: | ---: |
| Mean tile request to first draw (ms) | 70.8 | 532.5 | 497.2 | 74.6 |
| First draws per second during pan | 92.9 | 24.5 | 28.9 | 93.2 |
| Visible tiles ready at requested level, time-weighted | 95.9% | 20.0% | 23.3% | 96.1% |
| Time from last camera step to all visible tiles ready (s) | 0.166 | 2.942 | 2.709 | 0.174 |

For a separate fixed-workload comparison, one client sent 48 sequential WADO
requests for four adjacent native-resolution frames each. Each pass excluded one
warm-up request and used the viewer's compressed transfer-syntax preferences.
The 192 ordered frame payloads (1,222,900 bytes per pass) matched by SHA-256.
Client latency covers sending the request through receipt of the complete
multipart body. It excludes payload parsing, hashing, decoding and drawing.

| Four-frame request metric | Block run 1 | S3 run 1 | S3 run 2 | Block run 2 |
| --- | ---: | ---: | ---: | ---: |
| Median (ms) | 23.9 | 88.8 | 85.2 | 21.9 |
| 95th percentile (ms) | 30.6 | 122.7 | 97.2 | 26.4 |
| Frames per second of request time | 160 | 42 | 46 | 178 |

## Native S3 reader, 8 December 2026

The original port 8044 now serves the ZIP with the Mbed TLS build from
`/opt/slidescape/releases/04119db-s3-native`. A separate test uploaded the
four loose IDC Part 10 objects (204,707,274 bytes total) to the same trial
prefix using conditional PUTs. With local source objects masked, all four
metadata records and ten sampled frames matched across the loose S3 objects,
the S3 ZIP and the block-backed archive. The loose S3 objects remain in the
bucket for future tests. The temporary comparison services were stopped.

The same viewer replay, ports, slide, workload and run order described above
produced these results with the final build. Each run used a fresh viewer
process and the block control used the same updated archive executable.

| Metric | Block run 1 | S3 run 1 | S3 run 2 | Block run 2 |
| --- | ---: | ---: | ---: | ---: |
| Mean tile request to first draw (ms) | 72.6 | 297.5 | 279.0 | 86.8 |
| First draws per second during pan | 93.1 | 65.4 | 72.8 | 93.4 |
| Visible tiles ready at requested level, time-weighted | 96.0% | 59.8% | 69.8% | 95.9% |
| Time from last camera step to all visible tiles ready (s) | 0.216 | 1.109 | 1.031 | 0.166 |
| Fixed four-frame request median (ms) | 21.2 | 33.3 | 32.9 | 22.3 |
| Fixed four-frame request 95th percentile (ms) | 26.4 | 47.3 | 42.9 | 26.6 |
| Fixed workload frames per second of request time | 182 | 115 | 117 | 177 |

All 192 fixed-workload frame hashes matched in each pass. The viewer reported
zero failed requests or fallbacks in the final statistics from all four runs.

## S3 request workers on two vCPUs, 9 December 2026

Three temporary services used the same Ubuntu Release binary, S3-backed ZIP
and masked local objects. Each workload ran with 1, 2, 4, 4, 2 and 1 workers.
The table gives the range of the two runs for each setting. The Mac viewer
replayed the native-resolution pan described above through an SSH tunnel.

| Metric | 1 worker | 2 workers | 4 workers |
| --- | ---: | ---: | ---: |
| Mean tile request to first draw during pan (ms) | 181–283 | 108.7–108.8 | 89.4–90.7 |
| Newly drawn tiles/s during pan | 71.4–89.5 | 92.0–92.2 | 92.6–93.0 |
| Visible tiles ready during pan | 66.6–90.3% | 93.9–94.2% | 94.8–94.9% |
| Time to settle after pan (s) | 0.40–1.18 | 0.22–0.27 | 0.16–0.18 |
| Median dispatch queue time over the full replay (ms) | 84.6–199.5 | 5.3–9.4 | 0.017 |
| Fixed workload, 1 connection (frames/s) | 125–126 | 121–134 | 120–130 |
| Fixed workload, 8 connections (frames/s) | 387–389 | 571–610 | 651–679 |
| Fixed workload, 8 connections, median four-frame request (ms) | 76.8–79.3 | 46.2–51.4 | 36.8–44.9 |

Each fixed pass fetched the same 48 four-frame responses after warming each
persistent connection. Throughput counts all 192 frames over wall time. Ordered
frame hashes matched across worker settings within each benchmark invocation.
All six viewer runs finished with zero failed requests and zero fallbacks.
Service CPU time was 0.31–0.34 seconds per full replay across all settings.
Four workers gave the lowest interactive latency on this fixture. The benefit
came primarily from overlapping independent requests. A serial client saw
similar throughput across all settings.

## Readiness-driven archive I/O on two vCPUs, 9 December 2026

The four-worker live service at revision `768805e` and a temporary four-worker
candidate served the same S3-backed ZIP with local objects masked. For the
sustained test a client on the Ubuntu node issued 768 four-frame requests per
pass over warmed persistent connections, cycling through 48 frame groups.
Each pass verified the 3,072 ordered frame payloads against the baseline using
SHA-256. The ranges below cover two passes in baseline/candidate/candidate/baseline
order at each concurrency. Client throughput includes sending each request and
receiving its complete multipart body. Hashing happened after the timed interval.

| Local client workload | Live four-worker service | Readiness-driven service |
| --- | ---: | ---: |
| 8 connections, frames/s | 1,457–1,677 | 2,397–2,739 |
| 8 connections, p95 four-frame request (ms) | 23–30 | 18–24 |
| 32 connections, frames/s | 1,499–1,681 | 6,596–7,442 |
| 32 connections, p95 four-frame request (ms) | 84–138 | 25–44 |

Through the SSH tunnel the short eight-connection workload delivered 630–665
frames/s on the live service and 641–658 on the candidate. A single Mac viewer
replayed the native-resolution diagonal pan four times per service. Candidate
mean request-to-first-draw latency was 95–101 ms across those four runs. Visible
coverage was about 95% in three runs and 46% in one. The live service gave
96–159 ms and 86–95% coverage. The low-coverage run had a temporary spike in
viewer HTTP time. Its cause was unconfirmed and it did not recur in the two
additional instrumented passes. Latency of tiles actually drawn during a pan
must be interpreted alongside visible coverage.

A second client on the node then drained an 11,081,311-byte response slowly
throughout one viewer replay per service. Mean request-to-first-draw was 101 ms
on the live service and 93 ms on the candidate, with roughly 95% coverage on
both. The offline regression isolates the backpressure case with a single
worker and checks that the byte reservation returns to zero on disconnect.

Two simultaneous Mac viewer processes also replayed the same pan against each
service. The two candidate viewers averaged 87 and 97 ms to first draw with
95.1% coverage. The live viewers averaged 96 and 102 ms with 94.6–94.7%
coverage. All viewer passes finished with zero failed requests and zero
fallbacks. The temporary candidate was used for this comparison only.
