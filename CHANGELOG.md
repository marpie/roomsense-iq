# Changelog

All notable changes to this fork of RoomSense IQ are documented in this file.
This lists the changes that exist in this branch but not in the original
`roomsense/roomsense-iq` repository.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [Unreleased]

### Added
- **Optional dashboard login.** Session-cookie authentication that protects the
  web dashboard and configuration. Auth is opt-in — enforced only once a
  dashboard password is set in Settings (existing devices and first-time SoftAP
  setup are unaffected). A login page issues an `HttpOnly` session cookie; all
  configuration/data endpoints, the dashboard pages, and the `/ws` WebSocket
  require it (the cookie rides the WebSocket handshake, so live slider/config
  writes are protected too). Includes a "Dashboard Login" settings section and a
  Logout link. Note: traffic is plain HTTP, so this guards against casual access
  on the LAN, not a network eavesdropper.
- **Location tag on the Main Dashboard.** The device Location Tag is now shown in
  the dashboard header and in the browser tab title, making it easy to tell apart
  multiple units when several dashboards are open at once (issue #16).
- **`utilities` firmware component.** A shared component housing the
  moving-average helpers (extracted from the `ld2410` driver) for reuse.
- **`AGENT.md`.** Repository guide describing the firmware/dashboard architecture,
  build commands, and conventions.

### Changed
- **SoftAP only when offline.** The configuration access point is no longer
  advertised continuously. With saved credentials the device connects in
  station-only mode; the AP is brought up only when no connection can be
  established (after repeated reconnect failures) and is hidden again once
  connected. A portal-initiated setup keeps the AP up briefly so the success
  page can be shown.
- **MQTT broker accepts hostnames.** The broker "location" field now accepts a
  domain name / FQDN in addition to an IPv4 address (issue #5); the broker-URI
  buffer was sized accordingly.
- **Quieter light readings.** Light-sensor values are smoothed with a moving
  average and rounded, and the light MQTT publish interval was lengthened
  (2 s → 15 s) to cut the volume of Home Assistant data points. *(from the
  tofurky community fork)*

### Fixed
- **Type-safety build warnings.** Resolved the `-Wincompatible-pointer-types`
  warnings (light-sensor discovery calls, an `int32_t`/`uint16_t` mismatch in the
  SGP40 self-test, and the `Sender_Task` FreeRTOS signature) and removed stray
  `static` function prototypes declared in headers (`-Wunused-function`).
- **Transposed `calloc()` arguments** in the MQTT event handler. *(from the
  tofurky community fork)*

### Contributors
- Markus Piéton
- Matt Merhar (tofurky community fork: light-sensor smoothing, moving-average
  utilities component, `calloc()` fix)
