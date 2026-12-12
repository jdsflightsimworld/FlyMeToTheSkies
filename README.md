# FlyMeToTheSkies

A small Windows app that reads your aircraft's position from **Microsoft Flight Simulator 2024** every second and serves it as a local HTTP API, this app will provide real time information to https://flymetotheskies.com webpage, so once you connect the web to this application, you'll be able to see the real time position of your aircraft, along with other parameters such as the speed, altitude, etc.
It also provides information to the webpage about waypoints, airways and procedures, so it can show your SimBrief route in the map.

![Icon](FlyMeToTheSkies/icon.png)

## Features

- Shows the aircraft model selected in the simulator.
- Shows the simulator connection status (green when connected, red when not).
- Shows the current latitude and longitude, with a link that opens the position in Google Maps.
- Shows heading, altitude, indicated airspeed (IAS), ground speed, flight time and real flight time.
- Publishes all this data as JSON at `http://localhost:8080/api/position`, with CORS enabled (`Access-Control-Allow-Origin: *`) so any web page can call it.
- Serves navigation data read from the simulator's own database: waypoints, airways, SIDs, STARs and approaches, each with the list of its waypoints.
- Configurable port, remembered between sessions.
- Lives in the system tray: the window's close button sends it to the tray, and double-clicking the tray icon brings it back. To quit, click the **Quit** button in the window, or right-click the tray icon and choose **Exit**.
- Reconnects automatically when the simulator is started or restarted.

## Requirements

- Windows 10 or 11 (64-bit).
- Microsoft Flight Simulator 2024.

- [Microsoft Visual C++ Redistributable (x64)](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist), a recent version. Most PCs already have it. The installer checks for it and, if it is missing, offers to open Microsoft's download page.

The simulator's SimConnect library is built into the executable, so you don't need to install the MSFS SDK.

## Installation

Run `FlyMeToTheSkiesSetup.exe`. It installs the app for your user, in `%LOCALAPPDATA%\Programs\FlyMeToTheSkies`, so it doesn't need administrator rights. It also:

- adds FlyMeToTheSkies to the Start menu and, optionally, to the desktop;
- registers it in **Settings > Apps**, from where you can uninstall it;
- checks for the Visual C++ Redistributable and, if it is missing or too old, asks whether you want to open Microsoft's download page.

To update, run a newer `FlyMeToTheSkiesSetup.exe`: it closes the running app and replaces it. Uninstalling can also remove the saved settings.

## Usage

1. Run `FlyMeToTheSkies.exe`.
2. Start a flight in MSFS 2024. The status turns green and the coordinates start updating.
3. Call the API from your web page or browser:

```
GET http://localhost:8080/api/position
```

```json
{
  "connected": true,
  "valid": true,
  "aircraft": "A350-900 (Default Cabin)",
  "latitude": 40.47192600,
  "longitude": -3.56264000,
  "altitude": 5320.4,
  "heading": 323.5,
  "headingTrue": 324.6,
  "indicatedAirspeed": 182.3,
  "groundSpeed": 196.8,
  "onGround": false,
  "flightTime": 1425,
  "flightTimeText": "00:23:45",
  "realTime": 712,
  "realTimeText": "00:11:52",
  "timestamp": 1730800000
}
```

| Field | Description |
|---|---|
| `connected` | `true` when the app is connected to the simulator. |
| `valid` | `true` while a flight is loaded and readings are being received. `false` while no flight is loaded (main menu, loading screen); then the position and the other values must be ignored. |
| `aircraft` | Aircraft model selected in the simulator, or `null` while there is no data. |
| `latitude`, `longitude` | Aircraft position in decimal degrees. |
| `altitude` | Altitude above mean sea level, in feet. |
| `heading` | Magnetic heading, in degrees (0–360). |
| `headingTrue` | True heading, in degrees (0–360). |
| `indicatedAirspeed` | Indicated airspeed (IAS), in knots. |
| `groundSpeed` | Ground speed, in knots. |
| `onGround` | `true` while the aircraft is on the ground. |
| `flightTime` | Time airborne since the last takeoff in simulator time, in seconds. Runs faster with simulation rate. |
| `flightTimeText` | The same flight time formatted as `hh:mm:ss`. |
| `realTime` | Real (wall-clock) time airborne since the last takeoff, in seconds. Not affected by simulation rate. |
| `realTimeText` | The same real time formatted as `hh:mm:ss`. |
| `timestamp` | Time of the last reading (Unix seconds). |

### Flight time

Both times start counting at takeoff (when the aircraft leaves the ground) and stop at landing, keeping the last value until the next takeoff. Both stop while the simulator is paused. If the app is started or connects while the aircraft is already flying, they count from that moment.

- `flightTime` uses simulator time: at 4x simulation rate, one real minute adds four minutes.
- `realTime` uses the PC clock: one real minute always adds one minute, whatever the simulation rate.

At 1x simulation rate both values are the same.

A minimal example page is included in [`FlyMeToTheSkies/test.html`](FlyMeToTheSkies/test.html).

## Navigation data

These endpoints read the simulator's navigation database (the same one the in-sim flight planner uses), so they need the simulator to be running. Parameters are case-insensitive. Altitudes are in feet, distances in nautical miles and coordinates in decimal degrees.

| Endpoint | Parameters |
|---|---|
| `GET /api/waypoint` | `ident` (required), `region`, `type` (`W` waypoint, `V` VOR, `N` NDB) |
| `GET /api/airway` | `name` (required), `ident` (required: any waypoint on the airway), `region`, `type` |
| `GET /api/sid` | `airport` (required), `name`, `runway`, `transition` |
| `GET /api/star` | `airport` (required), `name`, `runway`, `transition` |
| `GET /api/approach` | `airport` (required), `name`, `transition` |

### Waypoint

```
GET /api/waypoint?ident=BOMBI&region=ED
```

Returns the waypoint's position, its type and the airways that go through it, with the previous and next waypoint on each airway and the minimum altitudes.

If several waypoints share the ident and no `region` is given, the one closest to the aircraft is returned, and the others are listed in `alternatives`.

### Airway

```
GET /api/airway?name=L603&ident=BOMBI&region=ED
```

The simulator stores airways as links between waypoints, so you have to give one waypoint on the airway. The app follows the airway in both directions from it and returns `waypoints`: the whole airway in order, with `minAltitudeToNext` for each segment. If the waypoint is not on that airway, the error lists the airways that do go through it (`airwaysAtWaypoint`).

### SID and STAR

```
GET /api/sid?airport=LEMD                      -> list of SIDs with their runways and transitions
GET /api/sid?airport=LEMD&name=NAND3N          -> one SID
GET /api/star?airport=LEMD&name=ADUX3D&runway=32R
```

For one procedure, the answer contains:

- `runwayTransitions`: each runway transition with its `waypoints`.
- `commonWaypoints`: the common part of the procedure.
- `enrouteTransitions`: each en route transition with its `waypoints`.
- `waypoints`: the full procedure in flying order. For a SID that is the runway transition, then the common part, then the en route transition. A STAR runs the other way. A transition is included only when exactly one is left after filtering, so pass `runway` and `transition` to pick them.

### Approach

```
GET /api/approach?airport=LEMD                                  -> list of approaches
GET /api/approach?airport=LEMD&name=ILS Z 32R&transition=PDT
```

Approaches are named as `TYPE [SUFFIX] RUNWAY`, for example `ILS Z 32R`, `RNAV Y 18L` or `VORDME 32L`, or `VOR-A` for circling approaches. Spaces, dashes and `RWY` are ignored when matching, so `ILS Z RWY 32R` also works.

The answer contains `transitions` (each with its `waypoints`), `finalWaypoints`, `missedApproachWaypoints` and `waypoints`. `waypoints` is the selected transition, when exactly one is left, followed by the final approach.

### Waypoints of a procedure

Each element of a procedure's waypoint arrays is one leg of the procedure:

| Field | Description |
|---|---|
| `ident`, `region`, `icaoType` | Fix the leg ends at. Empty for legs that end at an altitude or a heading, such as `VA` or `CA`. |
| `latitude`, `longitude` | Position of the fix, or `null` when the leg has no fix. |
| `leg` | ARINC 424 leg type: `IF`, `TF`, `CF`, `DF`, `VA`, `CA`, `RF`, `HM`, and so on. |
| `altitudeConstraint` | `NONE`, `AT`, `AT_OR_ABOVE`, `AT_OR_BELOW` or `BETWEEN`. |
| `altitude1`, `altitude2` | Constraint altitudes in feet. `altitude2` is only set for `BETWEEN`. |
| `speedLimit` | Speed limit in knots, or `null`. |
| `course`, `courseIsTrue` | Leg course in degrees, and whether it is true (otherwise magnetic). |
| `distance`, `distanceUnit` | Leg distance in `nm`, or in `min` for holds defined by time. |
| `turn` | `NONE`, `LEFT`, `RIGHT` or `EITHER`. |
| `flyOver` | `true` for a fly-over fix. |
| `verticalAngle` | Descent angle in degrees, or `null`. |
| `iaf`, `if`, `faf`, `map` | Marks the initial, intermediate and final approach fixes and the missed approach point. |

### Errors

Errors return a JSON object with an `error` message:

- `400` when a required parameter is missing.
- `404` when something is not found. When it helps, the error also lists what is available, for example the SIDs of the airport or the transitions of a procedure.
- `503` when the simulator is not connected.
- `504` when the simulator takes too long to answer.

### Changing the port

Type a new port in the **Port** field and click **Apply** (or press Enter). The app stops listening on the old port and starts on the new one. If the new port can't be opened, it keeps using the previous one. A port can also be passed on the command line, which takes precedence over the saved one:

```
FlyMeToTheSkies.exe 9000
```

To reach the API from another computer on your network, use this PC's IP address instead of `localhost`. Windows Firewall may ask for permission the first time.

## Building from source

1. Install Visual Studio with the **Desktop development with C++** workload.
2. Install the **MSFS 2024 SDK**. Its installer sets the `MSFS2024_SDK` environment variable, which the project uses to find SimConnect.
   The SDK is downloaded from inside the simulator:
   1. Start MSFS 2024 and open **Options > General Options > Developer**, then turn **Developer Mode** on. The Developer Mode toolbar appears at the top of the screen.
   2. In that toolbar, open **Help > SDK Installer**. A browser window opens and downloads the current SDK installer (an `.msi` file).
   3. Run the `.msi` and follow the setup. Install Visual Studio first (step 1): the SDK installer detects it during setup, so if you add Visual Studio later, re-install the SDK.
   4. Restart Visual Studio (or sign out and back in) so it picks up the new `MSFS2024_SDK` variable.
3. Open `FlyMeToTheSkies/FlyMeToTheSkies.sln` and build the **Release | x64** configuration.

The executable is written to `FlyMeToTheSkies/x64/Release/FlyMeToTheSkies.exe`, and the installer, which embeds it, to `FlyMeToTheSkies/x64/Release/FlyMeToTheSkiesSetup.exe`. The installer project (`FlyMeToTheSkies/Setup`) is built after the app and uses the static C runtime, so the installer itself runs on any PC.
