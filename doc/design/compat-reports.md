# Compatibility reports

The frontend's **Report compatibility...** dialog sends a report on how a
title runs to a compatibility service, or copies it for one. The report and
the dialog are service-neutral; each service is a *target*.

## Rules

- Nothing leaves the computer until the user clicks the dialog's send
  button, under a preview of exactly what is sent: the URL, the headers
  (the token shown as `<hidden>`) and the body, or the text to copy.
- The EmuReady lookups (games, CPUs, GPUs...) are also sent only on a
  click, and send only their search text.
- No telemetry, nothing automatic. Tokens and personal data never go into
  a URL, and are never logged. The report carries no user name, e-mail or
  path; a screenshot's path stays local.
- Requests identify Xermu with the User-Agent `Xermu/<version>`.

## The report

`CompatReport` (`src/frontend/compat_report.hpp`) holds:

| Part | Fields |
|---|---|
| Title | name, title ID, XBE region, XDK build, disc type (folder, XISO, CCI, archive) |
| Xermu | version (`git describe`) |
| Host | OS and version, CPU, GPU, driver, RAM |
| Settings | kernel (HLE, guest kernel, LLE kernel, BIOS), renderer (Vulkan, push buffer parser), render scale |
| User | rating, notes, optionally a screenshot |

The rating is Xermu's own scale, the six levels most services use:
**Perfect**, **Playable**, **In-game**, **Intro / menu**, **Loads**,
**Nothing**. Each target maps them to its own labels.

`report_fields()` lists the report as label/value pairs; `report_text()`
formats them as plain text or Markdown for the copy targets.

## Targets

A target is an entry in `kTargets`: a name, a kind, a URL and its six
rating labels. Adding a service without an API is one entry.

| Kind | Sends | Entries |
|---|---|---|
| `Browser` | copies the report as Markdown to the clipboard and opens the service's submit page; the user pastes it and attaches the screenshot there | EmuReady (web form), EmuRank, clipboard only |
| `EmuReady` | an HTTPS POST to EmuReady's API | EmuReady |

### EmuReady

EmuReady's mobile tRPC API (`https://www.emuready.com/api/mobile/trpc`,
documented in its repository's `docs/MOBILE_API.md`). A report is a *PC
report*:

- `pcListings.create` (POST, `{"json": {...}}`, Clerk JWT as
  `Authorization: Bearer`): `gameId`, `emulatorId`, `performanceId`,
  `cpuId`, `gpuId`, `memorySize` (GB), `os` (`WINDOWS`, `LINUX`, `MACOS`,
  `FREEBSD`, `OTHER`), `osVersion`, `notes`. The fields EmuReady has no
  place for (Xermu version, settings, driver, title ID, region) go into the
  notes, under the user's own text.
- Lookups for the IDs (public GETs, input as a `?input=` JSON with the
  search text only): `games.get` (search, Microsoft Xbox system),
  `emulators.get` (search "Xermu"), `general.systems`,
  `general.performanceScales` (the rating labels to IDs), `pcListings.cpus`
  and `pcListings.gpus` (search by model). The user picks among the hits.
- An issued API key, when given, goes in `x-api-key`; it identifies a
  client and does not sign anyone in, so creating a report needs the
  user's Clerk token.

The token and key are stored in the settings file (`[report]`), typed into
the dialog's password fields.

### Networking

`fetch::http_request()` runs curl, as the patch and title-name fetches do.
The URL, headers and body go in a config file in the user's folder (owner
read/write only, removed after the request), so the token is never on a
command line. HTTPS only; plain HTTP only to `127.0.0.1` (the mock server
of the tests). `XERMU_REPORT_EMUREADY_URL` points the EmuReady target at
another API base, such as a local mock server.

## Tests

- `test_frontend`: the report text, the rating labels per target, the
  EmuReady body, the lookup parsing.
- `compat_report_mock`: `test_frontend --report-mock <url>` sends a report
  to a local mock server (`tools/compat_report_mock_test.py`, on
  127.0.0.1), which checks the method, path, headers and body.

No report has been sent to a real service.

## Open

- Xermu is not listed as an emulator on EmuReady yet: the EmuReady target
  says so and cannot send until it is.
- Clerk session tokens expire quickly; a sign-in flow for desktop apps, or
  a long-lived token, is a question for EmuReady.
- EmuReady's create has no screenshot field.
