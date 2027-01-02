# RotorLab GC changelog

RotorLab GC is built on QGroundControl. RotorLab's releases come first; the history inherited from upstream QGroundControl follows, unchanged, under [Upstream QGroundControl history](#upstream-qgroundcontrol-history).

## [RotorLab GC] 5.10.0

- Disconnecting or enrolling again now keeps checklists, flight reports and flight logs that have not been sent. You can send them first, keep them, save them as files, or remove them.
- Sending to your server is more dependable.

**What to do:** update before you disconnect a station or enroll it again. Send what is waiting before you disconnect: your server may not be able to take it afterward.

## [RotorLab GC] 5.9.0

RotorLab GC is a modified version of QGroundControl. Changes since 5.8.0:

- **Fixed**: on PX4, an answer from the aircraft that arrived late could undo a flight mode the pilot had just chosen on the transmitter or on another station. After a takeoff request GC could still send the arm command, and after a pause GC could still send the altitude change. GC now drops those follow-up steps when the flight mode changed to something nobody at this station asked for, or when the aircraft was disarmed, while GC was waiting, and it tells the pilot which step was not sent.
- **Fixed**: with the Fleet Connector, a checklist is now saved on the station before it is sent and stays there until the Fleet Server accepts it, so a closed program or a lost connection no longer loses it. A checklist the server refuses is kept, not sent again, and the connector log says that it was not filed and why.
- **Fixed**: GC could crash while closing, after the window was gone, because the live video relay's session called into a transport that was already deleted.
- **Before you upgrade**: the PX4 fix was tested against a simulated PX4 aircraft, with a second MAVLink source standing in for the transmitter; nothing was tried on a real aircraft. A mode change in the last heartbeat before the answer is not seen yet, and a disarm while the aircraft is already disarmed shows nothing on the link, so after a takeoff GC reports a changed flight mode only.

## [RotorLab GC] 5.8.0

RotorLab GC is a modified version of QGroundControl. Changes since 5.7.0:

- **Fixed**: a step that follows an aircraft's answer is no longer sent when you sent another command in the meantime. On PX4, a takeoff answered late could still make GC send an arm command after you pressed Disarm, Return or Land: after Disarm the aircraft was armed again, after Return or Land the aircraft refused the arm command. GC no longer sends it.
- **Fixed**: on PX4, a pause with an altitude change could pull the aircraft to Hold and climb it over a Return or Land you pressed. GC no longer sends the altitude change when you sent another command first. A pause with an altitude change that nothing follows still works as before.
- **Fixed**: on ArduPilot, an altitude or go-to step is no longer sent when the switch to Guided mode failed or you chose another mode first.
- **Before you upgrade**: the PX4 fixes were tested against a simulated PX4 aircraft; the ArduPilot change by unit tests only. Nothing was tried on a real aircraft.

## [RotorLab GC] 5.7.0

RotorLab GC is a modified version of QGroundControl. Changes since 5.6.0:

- **Fixed**: an emergency stop or disarm pressed while the aircraft had not yet answered an arm request was refused by the app and not sent. It is now always sent.
- **Fixed**: with several aircraft connected, an alert could cover the Return, Land and Hold buttons.
- **Fixed**: on small screens, the Hold button could lie over an Arm button.
- **Better**: a mode change that is still being retried stops as soon as you send another command or the aircraft reports another mode.
- **Better**: a second tap on takeoff or start while the first is still waiting says so and sends nothing.
- **Before you upgrade**: this release was tested with simulated aircraft only, not with real aircraft.

## [RotorLab GC] 5.6.0

RotorLab GC is a modified version of QGroundControl. Changes since 5.5.0:

- **Before you upgrade**: nothing in this release has been tried on real aircraft, real cameras or a real RotorLab or Server installation, including the minimum versions listed here; testing used simulated aircraft and local test servers. The RotorLab Connector works with RotorLab 3.5.2 or later, as before. Pulling a mission group needs RotorLab 3.32.0 or later. Sending a live stream and recordings per aircraft needs Server 2.3.0 or later. The swarm features are for two or more aircraft; with one aircraft, or with per-aircraft video off, video is intended to work as in 5.5.0, except that with the feature on and the saved video source bound to an aircraft that is not connected, a lone aircraft's main view does not use that source. Whether you may fly more than one aircraft at a time depends on the rules where you fly and your own authorizations; in the United States, under Part 107, that needs a waiver of 14 CFR 107.35. GC checks no waiver or authorization, and nothing it shows is one, including a mission group's aircraft-per-pilot number.
- **Swarm planning**: with two or more aircraft connected, the Plan view has a Swarm panel with one row per aircraft, named as in the Fly view strip. You assign one plan to each aircraft by hand, from a .plan file, the RotorLab mission library, the plan in the editor, or a mission group pulled from RotorLab; nothing is assigned automatically. A plan made for another firmware or vehicle type is shown with a warning and not uploaded. Each upload goes only to the aircraft it was assigned to and says which; check the upload summary against the aircraft in front of you. The summary shows each aircraft's plan, waypoint count, takeoff, end action, upload result and spacing warnings.
- **Spacing warnings**: uploaded plans are compared with each other (30 m horizontally and 15 m vertically by default). The check does not use timing or live positions, and does not cover terrain, obstacles, other air traffic or aircraft without a plan uploaded from GC. Some altitude frames cannot be compared ("not checked: altitude frame"), and return paths are not checked. No warning does not mean the paths are clear.
- **Starting a swarm mission**: start one aircraft or a selected set, with a second confirmation for more than one. Starting can arm an aircraft on the ground and begin its mission. GC first sets each aircraft to its plan's first item and starts it only once the aircraft reports that item. The Swarm panel does not start an aircraft that reports it is in the air; resume it from the Fly view. Watch each aircraft: some in a set may start and others may not.
- **When a row is held**: when GC sees that a mission changed after upload, or that an aircraft was removed or replaced, shares its system ID or went quiet, it holds that row until you assign and upload again. The hold applies to the Swarm panel only: it does not remove the mission from the aircraft or stop it being started another way. A change made by another ground station is seen only where the autopilot reports plan ids.
- **Mission groups from RotorLab**: a pulled group is read only. A flight that starts while GC's upload of a pulled leg is on the aircraft is filed with that leg's sortie, when the group has one; check the filed flight. The group's planned aircraft, notes and aircraft-per-pilot number are shown as information only. The crew screen holds one aircraft selection, so with several aircraft a flight can be filed to RotorLab under the wrong aircraft: check the aircraft on each filed flight.
- **Swarm video**: per-aircraft video, off by default. Bind one video source to each aircraft; the Fly view shows the active aircraft's own feed, and a video grid shows one tile per aircraft. At most 4 feeds are decoded by default; decode load on a field laptop has not been measured. When GC cannot tell whose a feed is, the tile says so and shows nothing. GC cannot verify what a camera or address actually sends: a wrong binding, a binding by system ID alone, or another sender on a UDP or MPEG-TS port can put the wrong picture under an aircraft's name, so check each tile against its aircraft. Works with GC's own video receiver (the release builds) only.
- **Recording and live video per aircraft**: local recording follows the active aircraft, so changing the active aircraft changes what is recorded, and other feeds are not recorded. With two or more aircraft connected, a recording that belongs to no flight stays on this computer until the server can attach it to an aircraft. With Server 2.3.0 or later, GC sends a separate live stream for each eligible aircraft feed, as many as fit the decode limit and a bandwidth budget (4 Mb/s by default); the status line names any aircraft not streamed and why. The budget is not a hard limit on network use, especially at Full quality. An aircraft's own camera stream that is not bound to it is not forwarded over UDP or MPEG-TS.
- **Export for DJI or Litchi (preview, not a supported feature; untested with a DJI controller)**: the Plan view's file menu can write a plan, offline, as a DJI WPML route (.kmz), a KML route (.kml) or a Litchi waypoint CSV (.csv). No file of these kinds from GC has been tried on a DJI controller or confirmed in any pilot app. GC does not control DJI aircraft; it only writes a file. Check every waypoint, height and action in the pilot's app before flight. GC lists what a format cannot carry before you save, and items left out are not in the file. GC is designed to refuse the whole file where leaving a point out would change the route; do not rely on this in place of your own check. A launch height you typed is not used.
- **DJI flight logs from folders (preview, not a supported feature; untested with a DJI controller)**: unchanged from 5.5.0. Check each flight it files.
- **Known limits**: the Swarm panel and the video grid have not had a screen review. The video grid restarts its other tiles when an aircraft connects or leaves. Text added by RotorLab GC appears in English in every language setting.

## [RotorLab GC] 5.5.0

RotorLab GC is a modified version of QGroundControl. Changes since 5.4.0:

- **Before you upgrade**: the RotorLab Connector works with RotorLab 3.5.2 or later, as in 5.4.0. The DJI flight log preview needs RotorLab 3.27.0 or later; with an older RotorLab, GC sends no DJI logs and says so. A Device Key created before RotorLab added log sync cannot send DJI flight logs: make a new key with New key on the Devices page in RotorLab (Organization, Integrations, Devices) and enter it under RotorLab Connector. On a station that flies more than one aircraft, Return, Land and Hold, which used to go only to the active aircraft, can now go to a selected set or to all connected aircraft, and Arm can go to a selected set; the confirmation shows which. GC does not check whether flying more than one aircraft is allowed for you. In the United States, one person flying more than one aircraft at a time under Part 107 needs a waiver of 14 CFR 107.35.
- **License key and Device Key**: on the activation screen and the License settings page, a key that starts with `rl_` is recognized as a RotorLab Device Key. GC sends nothing to the license server and says which key activates GC (the RotorLab GC license key, which starts with RLGC-). A one-line hint under the key field names both keys.
- **DJI flight logs from folders (preview, not a supported feature; not yet tested with a DJI controller)**: a new "DJI flight logs" settings page beside the RotorLab Connector. Add one or more folders (a laptop folder, a microSD card or a shared drive), and GC sends the `DJIFlightRecord_*.txt` files it finds there, and in one level of subfolders, to RotorLab, which reads each log and files it. Off until you add a folder and turn it on; desktop stations only. GC only reads your files: it never moves, changes or deletes them. A file is sent only after its size and time have not changed for 10 seconds, and on Windows not while another program still has it open for writing. GC sends nothing while any aircraft connected to the station is armed; an aircraft whose link was lost while armed still counts as armed until its autopilot reports it disarmed, the operator presses "It has landed" for it, or 2 hours pass. GC asks RotorLab first which logs it already holds and does not send those again. The pilot, purpose and site from the crew screen can be sent with each log written at or after the crew pick. Logs waiting to be sent are kept through a restart and while offline. The Device Key is never shown or written to a log. A DJI controller plugged in by USB is not a folder: copy its logs to a folder first. DJI `.DAT` files are not sent.
- **RotorLab Connector, flights with no landing**: when an aircraft's link is lost while it is armed and its landing is not seen, GC does not file that flight to RotorLab, because GC does not invent a landing time. GC tells the operator so; file that flight in RotorLab from the aircraft's own log.
- **Swarm control**: with two or more aircraft connected to one station, the Fly view shows a vehicle strip with one card per aircraft (name, flight mode, battery, link age when the link is quiet, armed state); the active aircraft is outlined and marked "Active". Every command confirmation in the GC Fly view names the aircraft it goes to, lists every aircraft by name when it goes to more than one, and says when other aircraft are left alone. Return, Land and Hold can go to the selected aircraft or to all connected aircraft; Arm can go to the selected aircraft, with a second, separate confirmation. Go to location still goes to one aircraft only. Each aircraft's answer is shown. A banner with a sound names the aircraft for link lost and link back, low or critical battery, a mode change GC did not ask for, a disarm in flight and a landing. The arm confirmation shows each aircraft's configured link-loss and battery failsafe actions as last read from its own parameters. Each aircraft has one name, used in the strip, confirmations, alerts, TAK and Fleet telemetry. With one aircraft the Fly view is unchanged.
- **What swarm control does not do**: GC adds no limit on how many aircraft one person flies or commands, and checks no waiver or authorization. Whether you may fly more than one aircraft at a time depends on the rules where you fly and your own authorizations; nothing in GC makes such an operation lawful, and nothing it shows is an authorization. The remote pilot in command of each aircraft, and the operator, remain responsible for that aircraft and for every command sent to it. Group commands send the same command to each named aircraft; they do not coordinate, space or separate the aircraft, and they do not avoid collisions. GC changes no failsafe setting. With two or more aircraft connected, a command is not sent to an aircraft whose link is stale, except Return, Land and Hold, which are sent and reported as "link lost when sent".
- **Two aircraft on one system ID**: GC names the system ID and both links, and holds every command to that system ID until only the first aircraft is heard on it. Return, Land and Hold are never held: they go on every link that recently heard that system ID, never on a MAVLink forwarding link, so they can reach both aircraft. Give each aircraft its own system ID before flying.
- **Removing an aircraft** no longer changes the active aircraft. When the active aircraft itself is removed, a banner names the old and new active aircraft, and joystick and RC override output is held until the operator confirms the new one.
- **Build**: zlib is pinned to a fixed version for every platform, which fixed the Android 32-bit (armeabi-v7a) build and makes builds repeatable. The Linux AppImage's NOTICE names libsndfile1 1.0.31-2ubuntu0.3, the Ubuntu 22.04 security update it now carries.
- **Known limits**: the toolbar's vehicle selector still says "Vehicle 1", and QGroundControl's own "Connected to Vehicle 2" notice uses QGroundControl's numbering, not the aircraft's name. Text added by RotorLab GC appears in English in every language setting.

## [RotorLab GC] 5.4.0

RotorLab GC is a modified version of QGroundControl. Changes since 5.3.0:

- **Before you upgrade a TAK / ATAK station**: after the upgrade, a station reads no commands from ATAK markers, and "Commands to aircraft on" cannot be turned on, until its TAK callsign prefix is set or confirmed on the TAK / OpenTAKServer page. ROTOR, the shared default in earlier versions, can no longer be a prefix: a station that used it is offered its own prefix, made from "RL" and four characters of its station ID. Markers must now name the station and the aircraft, so markers such as `GOTO 2`, `HOLD 1` or `RTL ALL` no longer reach any aircraft. SEL is refused. Station position sharing to the TAK server is now off by default.
- **TAK / ATAK commands name their station**: a marker names the aircraft as this station publishes it to TAK, for example `HOLD ALPHA-1`, `ALPHA-1,3`, `ALPHA-ALL` or the aircraft's Fleet callsign. A marker that names no station, names SEL, names a station or aircraft not seen on the TAK server, or names this station but no aircraft, is not sent to any aircraft, and the Remote commands list shows why. GOTO still reaches one aircraft only. Changing the prefix turns "Commands to aircraft on" off. When another station on the TAK server uses the same prefix, this station sends no ATAK commands to any aircraft until about 2 minutes after the other station is last seen. Addressing is routing, not authentication: the name in a marker chooses which station reads it, does not show who placed it, and anyone who can post to the TAK server can write any name. ATAK operators never see a refusal, duplicate-prefix detection is best effort, and addressing applies only between stations on 5.4.0 or later. Give each station its own prefix.
- **TAK / ATAK station position**: new setting "Share this station's position with the TAK server" on the GCS location card, off by default for new and upgraded installs. With it off, the station still announces itself to the TAK server, with no location.
- **Plan view**: legs on the 2D map are drawn in the same terrain colors as the 3D view, with tick marks on red parts and dashes on violet parts, and the terrain profile shows the same colors and the number of legs in each state. Legs that use terrain-relative altitude are now checked in 2D. Obstacles, buildings and wires are not checked.
- **Network video**: GC shows network video again, with its own video receiver: H.264 and H.265 over UDP (RTP), RTSP, and MPEG-TS over UDP or TCP, on Windows, Android and Linux.
- **Video recording**: a new "Video recording and relay" settings page records the main video stream to this computer as received: Off, While armed (the default) or Always while video is received. When this station is enrolled with a Fleet Server, GC can upload each recording to it; the recording stays on this computer.
- **Live video to the Fleet Server**: when this station is enrolled with a Fleet Server, GC can send the live video to it for viewing in the server's console, at Full, Medium or Low quality (Medium and Low on Windows and Android with a suitable video encoder; Linux sends Full only).
- **License notices**: the Windows installer, the Android app and the Linux AppImage each list every library they include in NOTICE, with its version and license, and include each library's license file. The Linux AppImage now lists the Ubuntu 22.04 libraries, ICU 73 and the Qt libraries it carries, with each Ubuntu library's copyright file. The Windows install folder and the AppImage no longer include files used only to build software.
- **Fixes**: fixed a crash that could happen when a vehicle was removed while GC was still waiting for its camera to answer a request for camera information.
- **Known limit**: text added by RotorLab GC appears in English in every language setting.

## [RotorLab GC] 5.3.0

RotorLab GC is a modified version of QGroundControl. Changes since 5.1.1:

- **3D view of the plan**: in Plan view, the 3D button shows the plan over the terrain, and you can edit it there (move a point, change its height, and on supported vehicles set spline legs, heading and gimbal pitch). Colors show what GC's terrain data says about each leg; obstacles, buildings and wires are not checked. Windows and Linux only. The old Fly view 3D viewer is removed.
- **Linux**: a Linux x86_64 AppImage, for Ubuntu 22.04 or later, or another distribution with glibc 2.35 or later.
- **Signed offline activation**: GC opens without a connection only with an activation that RotorLab signed, checked against a RotorLab public key built into GC (RotorLab 3.7.0 or later). The License page shows the date until which GC can open without a connection. After upgrading from 5.1.1, start GC once with internet: until this device is activated, GC does not connect to vehicles. Once GC is open, the license gate never closes it or covers the screen while a vehicle is connected.
- **Offline terrain heights**: terrain heights saved for offline use by earlier versions are removed, because some were wrong. Open each offline area while online and select Resume Download. Saved map imagery is not affected.
- **Mission planning**: more reliable plan uploads to PX4, structure scans that ArduPilot accepts, a read-only breach return height with a note on how your autopilot uses it, terrain-based altitudes kept as saved, and clearer messages for plan files GC cannot open.
- **TAK / ATAK**: commands are read only from markers that the sending device reports as placed by a person (GC cannot verify this); GOTO needs a valid target and one aircraft; signed altitude and speed values (such as ALT -50 or ALT +150) are refused; TKOFF does not arm while ARM is off; a marker is never run twice; the Fly view shows when command markers were not sent to the aircraft; the TAK password is kept in the system key store.
- **Stored keys**: the Device Key is never saved in the settings file. On Windows, the Credential Manager entries are named "RotorLab GC - <account>". On Linux without a desktop keyring, the Device Key is kept for the session only.
- **Vehicle Setup**: the setup pages use the same page frame as the Application Settings pages.
- **Known limit**: text added by RotorLab GC appears in English in every language setting.

## [RotorLab GC] 5.1.1

RotorLab GC is a modified version of QGroundControl. Changes in this release:

- **Android app id**: the Android app is now `com.rotorlab.gc`, so it installs next to a stock QGroundControl on the same device. If you installed the 5.1.0 APK, 5.1.1 installs as a separate app, and its settings do not carry over from 5.1.0.
- **Android icon, splash screen and name**: the Android app now shows RotorLab GC's own icon, splash screen and name. 5.1.0 showed QGroundControl's.
- **Android USB permission**: the request for permission to use a USB device is now private to GC, so it is not shared with QGroundControl or another app on the device.
- **Windows installer**: the installer no longer includes Microsoft's debug runtime libraries or Qt's QML debugger plugins.
- **Licenses**: the Windows installer and the Android APK now include NOTICE and the license texts (Windows: next to bin/; Android: assets/licenses/).

## [RotorLab GC] 5.1.0

RotorLab GC is a modified version of QGroundControl. Changes in this release:

- **TAK / ATAK**: every command received from ATAK is listed on the TAK page and in a station command log, and ARM, TAKEOFF and GOTO also show a banner over the fly view. Every Command By ATAK verb is off until checked, "Send commands only from listed senders" is on, and "Verify server certificate" is on. An optional altitude warning level. TAK enrollment sends the username and password only over a verified connection.
- **RotorLab Connector**: flights file to RotorLab with RotorLab's own flight types, readiness words and open work orders on the crew screen, planned crew first, remote pilot in command changes recorded at the station and filed with the flight, and a queue that saves each flight at landing and files it once.
- **Device Key, license and start-up**: the Device Key is kept in the platform's key store where one exists, and is never touched while an aircraft is armed. The license is re-checked every 24 hours.
- **Settings**: every settings page fills the window and reflows to its width.

## Upstream QGroundControl history

> **Note:** This file only contains high‑level features or important fixes.

## [5.0] – Daily Build

- **New UI**: Combined compass + attitude instrument for enhanced navigation.
- **Instrument Selection**: Click on desktop or long‑press on mobile to switch instruments.
- **MAVLink Actions**:
  - Fly View & Joystick custom actions renamed from “Custom Actions” to **Mavlink Actions** (move your JSON files accordingly).
  - Support for setting individual MAVLink message rates in the Inspector.
  - Enabled MAVLink 2 signing.
- **Battery Display**: Dynamic bars with configurable thresholds (100%, Config 1, Config 2, Low, Critical).

---

<details>
<summary><strong>4.1</strong></summary>

### [4.1.2] – Not yet released
- **Bugfix**: Radio setup – double‑send of `MAV_CMD_PREFLIGHT_CALIBRATION` causing “Unable to send command.”

### [4.1.1] – Stable
- **Fix**: TCP link communications.

### [4.1.0]
- **Camera**: Support simple cameras (only `DIGICAM_CONTROL`) in Photo/Video control.
- **Parameters**:
  - Load from file even if missing on vehicle.
  - Diff dialog + selective param upload.
- **Video Streaming**: Capture individual images from the stream.
- **Fly**: Long‑press arm = Force Arm; click again to arm.
- **VTOL**:
  - Transition‑distance setting for takeoff/landing patterns.
  - Improved VTOL support throughout.
- **Maps**: Zoom up to level 23 (even without tiles).
- **Settings/Mavlink**: Forward traffic to specified UDP port.
- **Terrain Protocol**: Query GCS for terrain data (`TERRAIN_FRAME`) in mission planning.
- **Plan**:
  - VTOL Landing Pattern.
  - KML export improvements for 3D verification.
  - Terrain Profile with collision indications.
- **Fly**: Rearchitected view & controls for custom builds.

</details>

---

<details>
<summary><strong>4.0</strong></summary>

### [4.0.9] – Not yet released
- Don’t auto‑connect to second Cube Orange/Yellow composite port.
- **Plan**: Fix mission commands with altitude but no lat/lon.
- Fix view switching break after altitude‑mode warning.

### [4.0.8] – Stable
- **iOS**: Update file storage for Files app.
- **Mobile**: Fix Log Replay status‑bar file selection.

### [4.0.7] – Stable
- Fix video page sizing.
- **Virtual Joystick**:
  - Right‑stick centering fix.
  - Rover/sub reverse‑throttle support.
- Fix display of multiple ADSB vehicles.

### [4.0.6] – Stable
- **Analyze/Log Download**: Fix mobile download.
- **Fly**: Continue Mission & Change Altitude now available after pause.
- **PX4 Flow**: Video display fix.

### [4.0.5] – Stable
- **Solo**: Fix mission upload failures.
- **Plan**: Crash fix for Create Plan → Survey (fixed‑wing).

### [4.0.4]
- **Mobile File Save**: Incorrect extension fix.
- **Radio Setup**: Spektrum bind fix.
- **Plan/Fly**: Restore waypoint number display.

### [4.0.3]
- **Plan**:
  - Optional takeoff item.
  - Enforce takeoff before other items.
- **Video**: Low‑latency mode option.
- **ArduPilot**: Firmware list generation fix.

### [4.0.2]
- Fix MAVLink V2 negotiation via capability bits.
- Fix `AUTOPILOT_VERSION` response wait.
- **ArduPilot**: More reliable fence/rally support.

### [4.0.1]
- Fix ArduPilot mission‑item tracking in Fly view.
- Fix ADSB display.
- Fix Plan view map positioning.
- Fix Windows `0xCC000007B` startup error (VC++ runtimes).

### [4.0.0]
- **Flight**: ROI option + Cancel ROI toggle + ROI‑affected path color.
- **Windows**: 64‑bit builds, Qt 5.12.5.
- **ADSB**: SBS server & USB SDR dongle support.
- **Toolbar**: Scrollable on small screens.
- **Plan View**: New initial‑plan UI.
- **Editing Tools**: Corridor & Polygon click‑trace.
- **Performance**: No mobile path‑length limit.
- **ArduPilot**:
  - Motor Test page.
  - Copter: Simple/Super‑Simple modes, advanced tuning, 3.5+ support.
  - Plane: 3.8+ support.
  - Rover: Frame setup & 3.4+ support.
  - Airframe UI overhaul.
- **Plan/Pattern**: Named presets (Survey).
- **ChibiOS**: Improved bootloader support.
- **Misc**:
  - Camera API open to all firmwares.
  - Configurable MAVLink stream rates.
  - Structure Scan rewrite (old plans must be recreated).
  - Object‑avoidance, joystick action modes.
  - UDP RTP H.265, English‑only Linux TTS.
  - Automated Crowdin localization.
  - Korean & Chinese font improvements.
  - New QtQuick MAVLink Inspector.

</details>

---

<details>
<summary><strong>3.5</strong></summary>

#### [3.5.5]
- Fix MAVLink `memset` causing wrong ArduPilot GotoLocation commands.
- Disable Pause when fixed‑wing is landing.

#### [3.5.4]
- Update Windows drivers.
- Add FMUK66 flashing support.
- Guard against null GStreamer geometry.
- `.apj` file‑selection for custom flash.

#### [3.5.3]
- RTK Survey‑In limit → 0.01 m.
- Windows driver‑detection logic fix.
- GeoFence vertex crash fix.
- **PX4:** Add `MC_YAW_FF` to PID Tuning.
- **ArduPilot:** Fix bad chars in param‑file save.

#### [3.5.2]
- Fix Ubuntu AppImage startup.

#### [3.5.1]
- Update Windows USB drivers.
- Add CubeBlack Service‑Bulletin check.
- Fix PX4/ArduPilot logo in toolbar.
- OfflineMaps tile‑set count fix.

#### [3.5.0]
- **Plan GeoFence:** Fix loading from 3.4.
- **Structure Scan:** Height loading fix.
- **ArduPilot:** Home‑position fix (Issue #6840).
- Multi‑component param loading fix.
- Mobile file‑dialog delete fix.
- Fixed RTK station setting.
- Airmap integration.
- Add `ESTIMATOR_STATUS` FactGroup.
- Chinese/Turkish + partial German localization.
- Distance‑to‑GCS & Heading‑to‑Home instruments.
- Position dialog on polygon vertices.
- **Fixed‑Wing Landing**: Stop photo/video support.
- SHP polygon loading.
- Settings version bump (reset defaults).
- Orbit rotation direction toggle.
- Taisync 2.4 GHz ViUlinx HD link.
- NMEA GPS UDP port option.

</details>

---

<details>
<summary><strong>3.4</strong></summary>

#### [3.4.4]
- Notify desktop if newer version available.
- Fix Multi‑Vehicle Start/Pause (Issue #6864).

#### [3.4.3]
- Resume Mission display fix (Issue #6835).
- Home‑Position altitude fix (Issue #6846).

#### [3.4.2]
- Fix new mission items altitude = 0 bug (Issue #6823).

#### [3.4.1]
- Crash on quick terrain‑follow move fix.
- Terrain‑follow rate fields swapped fix.

</details>
