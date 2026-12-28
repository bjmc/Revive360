# Native GPS tagging inside di-camera-app (Gear 360 2016, AQK1)

The 2016 Gear 360 (SM-C200, firmware AQK1) has its own geotagging: the phone's Bluetooth
`widget-info-rsp` (see [01](01_camera_bt_protocol.md)) carried a GPS string, and the
`LOCATION_TAG` menu ([13](13_stock_remote_control.md), ID 31) switched it on and off. This
documents what that setter accepts and what it writes, so anyone else looking for better (or
simply scriptable) GPS tags does not have to reverse it again. Addresses are AQK1;
libmm-photo and libsif are the camera's own preinstalled libraries.

The short version: the setter only accepts whole arcseconds, so the resulting position is on a
~31 m × 17 m lattice, and it writes no altitude or heading. The stock app's coordinates were
coarse because of this parser, not because of the phone's location source.

## Chain

All of these are exported and can be called directly from code running inside the camera app:

| symbol | address | binary |
|---|---|---|
| `UI_Set_GPS_Info(char*)` | `0xf8840` | di-camera-app |
| `CUINETUtil::SetGPSInfo(char*)` | `0x2384f0` | di-camera-app |
| `CUINETFuncBluetooth::handle_bt_app_widget_info` | `0x23b8d0` | di-camera-app (calls `SetGPSInfo`) |
| `UI_Mm_Photo_Set_Gps_Tagging(bool)` | `0x17f978` | di-camera-app (tail call) |
| `UI_Mm_Camcorder_Set_GPS_Info(bool, char*)` | `0x1a5318` | di-camera-app (video path) |
| `mm_photo_set_gps_tagging(bool)` | `0xdf12c` | libmm-photo |
| `mm_photo_set_gps_coordinate(const char*)` | `0xdf540` | libmm-photo |
| `ImageGenerator::setGPSTagging/setGPSCoordinate` | `0x93d70` / `0x93da0` | libmm-photo |
| `ImageGenerator::runFromCapture` | `0x9d604` | libmm-photo |
| `GpsParser::getGpsInfo` | `0xc91c4` | libmm-photo |
| `ExifEncoder::putGpsIfd` | `0x2b9b0` | libsif |

`UI_Set_GPS_Info(char*)`: a NULL argument turns tagging off. Otherwise the string is copied into a
20-byte global (`0x4cd150`, so at most **19 characters**); `"UNKNOWN"` or an empty string turns
tagging off, anything else turns it on and passes the string to `mm_photo_set_gps_coordinate`.
`CUINETUtil::SetGPSInfo` does the same with a 20-byte copy at `0x502738` and additionally sets
the camcorder attribute; it is what the BT widget handler and the OSC handler call. No other
state is involved — the vconf keys `tag-gps-enable`, `tag-latitude`, `tag-longitude` belong to the
video attribute path only (`mm_util_convert_gps_data` → `mmf_camcorder_set_attributes`) and are
empty on this firmware. `UI_Init_GPS`, `UI_Gps_Is_Alive`, `UI_Gps_Power_Off`, `UI_Gps_Reset` and
`UI_Gps_Set_Vaild_Time` are `bx lr` stubs in AQK1, so the GPS age limit the stock app set is not
enforced.

Stills: `mm_photo_set_gps_tagging` sets `ImageGenerator+0x85`, `mm_photo_set_gps_coordinate` stores
a `std::string` at `ImageGenerator+0x94`. In `runFromCapture` the flag gates the parse: if set,
`GpsParser(coords).getGpsInfo(&sGpsInfo)` runs; if that returns nonzero, `DscImage::CopyImageData`
is called with the `sGpsInfo`, else with NULL. A photo taken while tagging is off has no GPS IFD
at all.

## The coordinate string

`GpsParser::getGpsInfo` (libmm-photo; read from `objdump -d` and the symbol table, no decompiler):

```
find 'X' in the string            -> if absent, fail
s[0] == 'N' (else 'S')            -> latitude N/S flag
s[X+1] == 'E' (else 'W')          -> longitude E/W flag
lat = stoi(s.substr(1, X-1))      -> integer seconds of latitude
lon = stoi(s.substr(X+2))         -> integer seconds of longitude
```

The degrees/minutes/seconds come from `/3600` and `/60` (compiler magic constants `0x91a2b3c5` and
`0x88888889`), with denominator 1 for every rational. So the whole grammar is

```
N<lat arcsec>X<lon arcsec>          e.g.  N201515XW11515
```

(° is `arcsec / 3600`, ′ is the remainder / 60, ″ is the remainder.) A leading `-` would be
parsed by `stoi`, but the hemisphere flag already carries the sign, so there is no fractional part
at all: **the native path is a whole-arcsecond grid**, 1″ ≈ 30.9 m N–S and ≈ 17.3 m E–W at 56° N.
That is the two-value GPS seen on the wintry session photos in `seasons/winter`.

## What it writes to EXIF

Setting the coordinate (for example `N201515XW11515` → 55°58′35″ N, 3°11′55″ W) and shooting
produces a 10-entry GPS IFD:

| tag | value |
|---|---|
| `GPSVersionID` | 2.2.0.0 |
| `GPSLatitudeRef` / `GPSLatitude` | N, 55/1 58/1 35/1 |
| `GPSLongitudeRef` / `GPSLongitude` | W, 3/1 11/1 55/1 |
| `GPSAltitudeRef` / `GPSAltitude` | 0 (above sea), **0/0 (undefined)** |
| `GPSTimeStamp` | e.g. 11:55:22 |
| `GPSMapDatum` | `WGS_84 ` (with a trailing space, not `WGS-84`) |
| `GPSDateStamp` | e.g. 2026:12:27 |

No `GPSImgDirection`, no `GPSProcessingMethod`, no `GPSHPositioningError`: `sGpsInfo` has room
only for the two DMS triples.

**Time stamp.** The GPS time comes from the camera clock, not from the phone's `utc_ms`:
libsif fills the GPS array from a `gmtime()` copy of the same system clock the local fields come
from (`DscOsalGetSystemTime` returns a `localtime` and a `gmtime` stamp side by side;
`ExifEncoder::putApp1` converts the GMT one). The camera's own zone is a fixed +9 h, which is
why the stamp can differ from `DateTimeOriginal` by that amount when the clock was set to something
other than real UTC. Even a correctly set phone time cannot put a chosen UTC value into
`GPSTimeStamp` through this path.

## Verdict

Do not use the native path for precise geotagging:

- whole-arcsecond coordinates (≈ 31 m × 17 m lattice at the necropolis) — map matching needs
  ~5–15 m,
- no altitude, no heading (`GPSImgDirection`), which `docs/geo-placement.md` needs for yaw,
- `GPSTimeStamp` derived from the camera clock as above,
- 19-character buffer and a fixed `WGS_84 ` datum string.

The controller's own writer (`camera/src/exif_gps.c`, libexif on the card after capture) covers
both launch modes, keeps full `double` precision, and writes altitude, heading and a correct
`GPSTimeStamp` / `WGS-84`; see [../geotagging.md](../geotagging.md) for how that is implemented.
