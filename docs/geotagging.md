# Geotagging: how the phone's position gets into the JPEG

Implementation notes for the geotagging feature (protocol `geotag` capability, §4/§5.3 of
[protocol.md](protocol.md)). The phone sends a `location` object with the capture request; the camera
controller (`g360rd`) writes the GPS EXIF tags into the JPEG on the card once the camera has finished
writing it, before the capture response is sent. The camera's own GPS setter is not used: it is
whole-arcsecond only and writes no altitude or heading ([17_native_gps.md](firmware/17_native_gps.md)).

## Pieces

| File | Role |
|---|---|
| `camera/src/capture.c` | parses `location`; runs the rewrite loop inside the capture lock; refreshes size/mtime |
| `camera/src/exif_gps.c` | the writer: libexif (dlopen) for the IFDs, JPEG APP1 scan and splice here |
| `camera/src/json.c` | nested-object support (`jobj_get_obj`) needed for `location` |
| `camera/src/api.c` | advertises `"geotag":true` |
| `camera/src/adapter_sim.c` | `SIM_PHOTO_APP0` marker: simulated captures put a JFIF APP0 before the EXIF APP1 |
| `app/.../location/LocationSource.kt` | position + true-north heading of the phone |
| `app/.../link/CameraController.kt` | attaches the fix to a capture; starts/stops the source with the setting |
| `app/.../protocol/{Protocol,ProtocolJson,CameraClient}.kt` | `GeoLocation`, capability, request JSON |
| `app/.../settings/AppSettings.kt`, `ui/SettingsScreen.kt` | the setting and the permission prompt |
| `app/src/main/AndroidManifest.xml` | `ACCESS_FINE_LOCATION` + `ACCESS_COARSE_LOCATION` (all Android versions) |

## Camera side

### Request

`parse_location` in `capture.c` reads the nested object from `jobj_parse`'s raw slice. `lat` and
`lon` must both be numbers for the capture to be geotagged; `alt`, `heading` and `utc_ms` are
optional numbers. Anything else (wrong type, missing `lat`/`lon`, `location` not an object) is
treated as absent and the capture proceeds untagged. The values are stored as sent: no range checks,
no rejection. The app normally sends `heading` in 0…<360; any other finite heading is normalised
into 0…<360 before it is written (so a negative heading from another client becomes its positive
equivalent), and a heading outside that range is not an error.

### Timing

`api_capture` runs the geotag loop after `wait_new_files` has found the new file(s), while it still
holds the capture mutex, the `capture.lock` flock and `g_srv.busy`: a concurrent DELETE cannot unlink
a file being rewritten, and a second capture still gets `409 busy`. The timeout path releases the
lock before returning `504` because there is nothing to tag. For each new file whose
`file_kind` is `photo` (RAW files are skipped): `path_resolve` to the card path, `exif_gps_write`,
then `stat()` and update the tracked `size`/`mtime` so the capture response and the next file
listing agree with the file on disk. A rewrite failure logs and leaves the file untagged; the
capture still returns it.

### libexif without headers

`exif_gps.c` does not link libexif: it `dlopen("libexif.so.12")`s the stock rootfs's library at run
time (host sim build loads the host's `libexif12`, same SONAME 12). The few
structs used have the stable public ABI declared locally. The first `exif_load` is serialised by a
mutex and only publishes success once every symbol is resolved. The entry dance: `exif_entry_new`,
`exif_content_add_entry` (takes its own reference), `exif_entry_initialize`, then
`exif_entry_unref` of the caller's reference. The payload is loaded with `exif_data_new` +
`exif_data_load_data` rather than `exif_data_new_from_data`: the default options (`IGNORE_UNKNOWN_TAGS`,
`FOLLOW_SPECIFICATION`) are cleared and `DONT_CHANGE_MAKER_NOTE` is set *before* loading, so nothing
the camera wrote is dropped or rewritten while parsing (the `DONT_CHANGE_MAKER_NOTE` option leaves
the camera's ~48 KB MakerNote, optical-axis calibration, alone).

libexif has no JPEG file API — only IFD/TIFF data. `exif_data_load_data` takes the APP1 payload
including the `Exif\0\0` prefix (needed for the thumbnail), and `exif_data_save_data` returns the
same form. Everything about the JPEG container stays in `exif_gps.c`.

**`dlopen` vs glibc (solved):** a *static* `g360rd` would carry the toolchain's embedded glibc
(Bookworm 2.36), and `dlopen`ing the camera's glibc-2.13 `libexif.so.12` from it aborts inside
`_dl_call_libc_early_init` (reproduced under qemu). `g360rd` is therefore linked dynamically
against the camera's own `libc.so.6` and friends from the sysroot (`camera/Makefile`: `-nostdlib
-nostartfiles` + `camera/start.S`, `-Wl,--dynamic-linker=/lib/ld-linux.so.3`; compat
`stat64`/`fcntl64` wrappers in `camera/compat_glibc213.c` map the newer headers' calls to the
camera libc's `__xstat64`/`__fxstat64`/`__lxstat64`/`__fcntl`). The binary needs only
`GLIBC_2.4`/`2.7`/`2.10`, so the camera's 2.13 loader satisfies it, and the loaded libexif sees
the same glibc. The sim smoke test (174 checks) passes with the ARM `g360rd` under qemu, linked
against the camera's glibc 2.13 rootfs and loading its `libexif.so.12.3.3`.

### Tags written

| Tag | Value |
|---|---|
| `GPSVersionID` | 2.2.0.0 |
| `GPSLatitudeRef` / `GPSLongitudeRef` | `N`/`S`, `E`/`W` from the sign |
| `GPSLatitude` / `GPSLongitude` | DMS rationals: degrees/1, minutes/1, seconds×10000/10000 (0.0001″ ≈ 3 mm) |
| `GPSAltitudeRef` / `GPSAltitude` | `0` above / `1` below; abs(alt)×1000/1000 (millimetres), when `alt` given |
| `GPSImgDirectionRef` / `GPSImgDirection` | `T` (true north); heading×100/100 (0.01°), when `heading` given |
| `GPSMapDatum` | `WGS-84` |
| `GPSTimeStamp` / `GPSDateStamp` | UTC from `utc_ms`, else the camera clock through `clock_to_utc()` |

The camera's originals already contain a GPS IFD (with empty coordinates); entries are updated in
place or added if missing. Existing other EXIF (Exif IFD, MakerNote, thumbnail) is preserved. The
fallback clock conversion cancels the shift `POST /api/v1/time` keeps in `g_srv.clock_shift_s`.

### APP1 splice

The writer finds the first `FFE1` segment whose payload starts with `Exif\0\0`, scanning the marker
segments between SOI and SOS. Files without an EXIF APP1 are left alone (the rewrite fails). The
new file is built as `<path>.g360tmp`: the original bytes from 0 to the start of the old APP1 (SOI
and any preceding APP0/JFIF and the like), the new `FFE1` + length + payload, then the original tail
from the end of the old APP1 (remaining markers such as XMP, the rest of the image). It is fsynced
and replaced into place (`replace_file()` in `util.c`). The prefix copy rather than "SOI then new
APP1" is what keeps APP0-first JPEGs (stitched files) intact.

The old file must leave the name before the rename: the camera's exFAT driver does not replace a
file on a rename over an existing name. It adds a second directory entry of the same name and the
old one stays first, so the geotagged copy existed on the card but `exif`/`exiftool`/the app kept
reading the original untagged file (the first hardware run looked like the tags had never been
written). `replace_file()` moves the old file aside as `<name>.g360old`, renames the new one into
place, then removes the backup; if that rename fails the backup is renamed back, so the original
is never lost. The sim smoke test runs `g360rd-host` under `tools/exfat_rename_shim.c` (an
`LD_PRELOAD` that moves a rename-over-existing target aside as `<name>.dupN` instead) so the same
mistake fails the test; with `EXFAT_SHIM_FAIL_RENAME` set in the sim dir, the shim fails the
geotag rename to cover the restore path.

## Android app

- The setting (`AppSettings.geotag`) is off by default. Turning it on asks for fine location (not
  approximate: a coarse fix is rejected by the 100 m accuracy limit) if not already granted; the
  toggle only turns on when fine permission is granted.
- `LocationSource` listens to `GPS_PROVIDER`/`NETWORK_PROVIDER` (with `LocationListenerCompat`, for
  API 29) and `TYPE_ROTATION_VECTOR`, plus `GeomagneticField` for the declination at the fix. The
  heading is the phone rear camera axis (device −Z, upright) relative to true north:
  `atan2(-R[2], -R[5]) + declination`, normalised to 0…<360. It is omitted while there is no
  reliable compass reading; a rotation-vector event whose own `accuracy` is `SENSOR_STATUS_UNRELIABLE`
  clears it too, not only the `onAccuracyChanged` callback. Fix acceptance: not older than 60 s,
  accuracy ≤ 100 m; a candidate replaces the current fix if it is notably more accurate, or within
  5 m and newer, or is much newer (> 15 s) and not far less accurate (within 3× the current
  accuracy), so an old GPS fix is not kept once the phone has moved on. Providers are requested
  even when system Location is off, so turning it on mid-session starts updates without a restart.
- A capture gets a `GeoLocation` only when geotagging is on, the camera advertises `geotag`, the
  permission is held and the mode is not `raw`. `location.start()` is called first so the latest
  provider update is available; `current()` returns null when no acceptable fix exists. The log
  line carries the accuracy only (`geotag ±12m`), never the coordinates.
- While the app is foregrounded `CameraController` collects `settings.geotag` and starts/stops the
  source with it; leaving the foreground cancels that job and stops the source.
- The request JSON has `lat`, `lon` and `utc_ms` always, `alt` and `heading` only when available;
  `accuracyM` stays on the phone.

## Tests

- `camera/tools/smoke_test.sh`: the `== capture` section sends a full `location` and checks the
  tags with `exiftool` (latitude/longitude/altitude/heading, direction ref `True North`), and that
  malformed/partial `location` is ignored, nonsense values are stored verbatim and RAW is untouched.
  The `== geotag regressions` section covers the review fixes: spaced JSON before `location`, the
  capture response's size/mtime vs the file on disk, an APP0-first capture (`SIM_PHOTO_APP0`), and
  heading normalisation (negative heading becomes 330°, 359.999° stays in 0…<360). The `== geotag
  regressions` section also covers the exFAT replace bug: `g360rd-host` runs under
  `camera/tools/exfat_rename_shim.c` (built as `out/exfat_rename.so` by `make smoke`), which makes
  a rename over an existing path leave the old entry and move the new one aside as `<name>.dupN` —
  the observed card behaviour. With the fix reverted this shim makes 13 checks fail, including the
  earlier geotag tag checks, so the same mistake cannot pass again. A second replace with
  `EXFAT_SHIM_FAIL_RENAME` present makes the final rename fail and checks the original untagged
  JPEG is still there and no `.g360old`/`.g360tmp` is left. The Docker build
  image installs `libimage-exiftool-perl` so these tag checks actually run there.
- `app/src/test/.../CameraClientTest.kt`: the `location` object is serialised with/without optional
  fields and the `geotag` capability is read. `LocationSource` and the controller lifecycle have no
  unit test harness (no Robolectric in the project) and are only compile-checked.
