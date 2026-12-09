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

To re-establish the tunnel after it closes:

```sh
ssh -N -L 127.0.0.1:18044:127.0.0.1:8044 slidescape-archive
```

The trial unit can be started after a reboot with
`sudo systemctl start slidescape-archive-s3-trial.service`.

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
