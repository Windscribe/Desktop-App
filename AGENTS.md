# AGENTS.md

This file provides guidance to AI coding agents working with code in this repository.

## Project Overview

**Windscribe Desktop VPN** - A production-grade, cross-platform VPN client for Windows, macOS, and Linux written in C++17 with Qt.

### What It Does

This application provides secure, private internet access by routing your traffic through encrypted VPN tunnels. It protects your physical location, blocks ads and trackers, prevents DNS leaks, and helps bypass censorship through multiple connection strategies.

**Current Version**: see `WS_VERSION_MAJOR`/`WS_VERSION_MINOR`/`WS_VERSION_BUILD` and `WS_BUILD_TYPE` in `cmake/integrations/windscribe.cmake`

**Supported Platforms**:
- Windows 10/11 (amd64, arm64), Windows Server 2022
- macOS (amd64, arm64); the minimum version is `CMAKE_OSX_DEPLOYMENT_TARGET` in the root `CMakeLists.txt`
- Ubuntu 22.04+, Fedora 36+, openSUSE Leap 15.6, Arch, immutable distros (amd64, arm64)

## Working in This Repository

**Active branches**: `master` (5.x) and `v2.26` (2.26). Update this line when a release branch is added or retired.

- **`master` is the 5.x line**, with the new QML GUI (`src/client/frontend/gui-qml/`).
- **Release branches `v2.x` are the 2.x line**, with the legacy Qt Widgets GUI (`src/client/frontend/gui/`, integration
  `gui.cmake`). Only the branches listed above are active; older `v2.x` branches still exist on the remote but are not
  maintained.
- **Which line you are on**: check `WS_VERSION_MAJOR` in `cmake/integrations/windscribe.cmake`.
- **Parts of this file describe master only.** On a 2.x branch, ignore the QML guidance (`gui-qml`, its fonts and
  screens, `build/gui-qml/`), and check every path against that branch; folder layout and include paths differ between
  the lines (e.g. engine sources are under `src/client/engine/engine/` on 2.x).
- **Where a change goes**: fixes for the shipping 2.x app go to the active `v2.x` branch and normally to `master` as well.
  New features go to `master` only.
- **Porting between lines**: the code has diverged enough that a fix often has to be re-implemented rather than
  cherry-picked. Re-check include paths and file locations on the target branch.
- **5.x upgrades from 2.x**: 5.x imports the 2.x settings and data on first run
  (`src/client/integrations/windscribe-legacy/`). A change to settings or stored data on `master` must keep that import
  working.
- **wsnet** lives in its own repository. Make wsnet changes there, then bump `GIT_TAG` in `cmake/fetch_wsnet.cmake`;
  never patch the fetched copy under `build/`.
- **`--dev-mode`** turns off signature verification and security checks. Use it only for local development; never ship
  it or recommend it for a release or CI build.
- **Merge requests** go to the internal GitLab repository. GitHub is a mirror; mirroring is triggered manually so that
  nothing secret leaks by accident. Commit messages use the format `<message> #<ticket>`.
- **`CHANGELOG.md`** is generated automatically; don't edit it as part of a normal change.

## Folder Structure

### Libraries

#### wsnet (fetched via CMake FetchContent)
Windscribe's custom networking library with anti-censorship capabilities. It is not vendored in this repository; it is fetched from its own Git repository at configure time via CMake FetchContent (see `cmake/fetch_wsnet.cmake`, which also pins the version) and built from source, with its own tests turned off. The paths below are relative to the fetched wsnet source tree (`build/<integration>/_deps/wsnet-src/`):
- `src/api/` - API interfaces (ServerAPI, BridgeAPI)
- `src/dnsresolver/` - Custom DNS resolver
- `src/httpnetworkmanager/` - HTTP client with TLS modifications
- `src/failover/` - Anti-censorship failover strategies
- `src/pingmanager/` - Ping implementation

### Platform-Specific Naming Pattern
Most components have separate implementations:
- `*_win.h/cpp` - Windows
- `*_mac.h/cpp/mm` - macOS
- `*_linux.h/cpp` - Linux
- `*_posix.h/cpp` - macOS + Linux shared code

## Build Commands

### Prerequisites

Install vcpkg from the [ws-vcpkg-registry](https://github.com/Windscribe/ws-vcpkg-registry), then set `VCPKG_ROOT` to the path you chose:
```bash
git clone https://github.com/Windscribe/ws-vcpkg-registry.git
# Windows
ws-vcpkg-registry\install-vcpkg\vcpkg_install.bat C:\path\to\vcpkg
# macOS/Linux
./ws-vcpkg-registry/install-vcpkg/vcpkg_install.sh /path/to/vcpkg
```

Install Python build dependencies:
```bash
python3 -m pip install -r tools/requirements.txt
```

**Linux only**: the privileged helper links libnftables, so the build host needs its development
headers: `libnftables-dev` (Debian/Ubuntu), `nftables-devel` (Fedora/openSUSE), `nftables` (Arch;
headers ship in the main package). The `nftables` runtime package is declared as a dependency in the
Linux installers.

### Building Libraries (Required First, Windows only)

From `tools/deps/`, run each `install_*` script (currently `install_openvpn_dco` and `install_wintun`). Pass `--arm64` to
`install_openvpn_dco` for ARM64; `install_wintun` installs both architectures. Libraries are placed in `build-libs/<product>/`
(or `build-libs-arm64/<product>/`).

### Building the Application

From the `tools/` directory, run `./build_all` (`build_all.bat` on Windows). `./build_all --help` lists every option; the
definitions are in `tools/base/arghelper.py`. Common ones:

```bash
./build_all                         # app + installer (+ bootstrap on Windows) for the default integration (gui-qml)
./build_all --debug                 # debug build
./build_all --dev-mode              # disables signature verification and relaxes path/permission/gid checks
./build_all --build-app             # app only; other --build-* options select other parts
./build_all --build-app --build-tests
./build_all --integration=cli       # another integration from cmake/integrations/ (cli = Linux CLI-only)
./build_all --static-analysis       # clang-tidy
./build_all --arm64                 # Windows: cross-compile ARM64 from x64; ARM64 hardware builds ARM64 natively
```

Signing uses the `--sign-*` and `--notarize` options and is normally done by CI (see Code Signing below).
Linux package types are chosen with `--build-deb` (default), `--build-rpm` and `--build-rpm-opensuse`.

**Output**: build trees are in `build/<integration>/`; installers and packages are placed in `build-exe/`.

### Running Tests

Build with `--build-tests` (it needs the app to be built too). Each test is a Qt Test executable named `<name>.test`, placed
directly in `build/<integration>/` and registered with CTest:

```bash
cd build/gui-qml
ctest                     # all tests
ctest -R locationsmodel   # tests whose name matches
QT_QPA_PLATFORM=offscreen ./locationsmodel.test   # one test directly (ctest sets offscreen itself)
```

### Linting

```bash
# Python linting (from root, as the lint:flake8 CI job runs it)
python3 -m flake8 --ignore=E402,E501 tools

# Translation checks (lists .ts files with untranslated or vanished entries, as the test:translations CI job does)
grep -rlE 'type="(unfinished|vanished)"' --include='*.ts' src
```

## High-Level Architecture

### Component Overview

The application follows a **layered architecture with privilege separation**, organized into distinct layers:
Frontend (GUI/CLI, `src/client/frontend/`) → Backend (`frontend-common/`) → Engine (`src/client/engine/`) →
privileged Helper (`src/helper/`, separate process) → OS.

**Key Architectural Notes**:
- The GUI is QML-based (`src/client/frontend/gui-qml/`)
- Engine runs in a separate QThread but same process as Frontend
- Helper is a completely separate process with elevated privileges
- Communication: Frontend ↔ Engine (Qt signals/slots), Engine ↔ Helper (binary serialization)
- The Engine initializes wsnet and makes all API calls through it; the Backend only uses wsnet's types

### Key Subsystems

**IPC Communication** (`src/common/ipc/`):
- QLocalSocket-based bidirectional communication
- `Connection` class manages client-server connections
- `Command` base class with binary serialization
- `BackendCommander` (`src/windscribe-cli/`) for CLI → GUI communication, with a connection timeout

**Protocol Implementations** (`src/client/engine/connectionmanager/connectors/`):
- `ConnectionFactory` creates the connection object for a protocol; every connection implements `IConnection`
- `openvpn/`: `OpenVPNConnection` (OpenVPN process lifecycle, config generation), plus the Stunnel (TLS wrapper) and
  WSTunnel (WebSocket tunnel) obfuscation managers
- `wireguard/`: `WireGuardConnection` (`_win`/`_posix`), including AmneziaWG
- `ikev2/`: `IKEv2Connection_win/mac/linux`, platform-native IPsec implementations

**Helper Communication** (`src/common/helper/helper_commands.h`):
- `HelperCommand` enum of privileged operations
- Binary serialization over platform-specific channels
- Client-side implementations in `src/client/engine/helper/`: `Helper_win`, `Helper_mac`, `Helper_linux` (the last two
  share `Helper_posix`)
- Commands include: firewall control, DNS config, VPN protocol start/stop, split tunneling

**wsnet Library** (fetched via FetchContent — see `cmake/fetch_wsnet.cmake`):
- Cross-platform API access with anti-censorship bypass
- Built-in failover mechanisms
- ServerAPI interface for Windscribe backend
- DNS resolver with custom server support
- HTTP manager with TLS modifications (SNI spoofing, ECH)
- Integration: initialized in `Engine` (`engine.cpp`), used by engine components through `wsnet::WSNet::instance()`
- The Windows and Linux helpers also use its DNS resolver to resolve split tunneling hostnames
  (`src/helper/<platform>/split_tunneling/hostnames_manager/`)

### Platform-Specific Code

**Windows** (`src/helper/windows/`, `src/client/engine/`):
- Windows service helper (Named Pipes communication)
- Firewall via the Windows Filtering Platform (WFP)
- Split tunneling via a WFP callout driver (`src/splittunneling/windows/`)
- IKEv2 via the RAS API
- WireGuard via wireguard-nt, loaded through `tunnel.dll` (`amneziawgtunnel.dll` for AmneziaWG) in a separate service
  (`src/utils/windows/wireguard_service/`)
- Code signing verification

**macOS** (`src/helper/macos/`, `src/client/engine/mac/`):
- LaunchDaemon helper process
- pfctl-based firewall (Packet Filter)
- Split tunneling via a Network Extension transparent proxy (`NETransparentProxyProvider`, `src/splittunneling/macos/`)
- IKEv2 via NEVPNManager (requires `com.apple.developer.networking.vpn.api` entitlement)
- Installation helpers for daemon updates
- **Note**: IKEv2 only works in Windscribe-signed builds with embedded provisioning profile

**Linux** (`src/helper/linux/`, `src/client/engine/`):
- systemd service architecture
- nftables firewall, managed through libnftables
- WireGuard via the kernel module when it is available, otherwise the userspace amneziawg-go; AmneziaWG always uses
  amneziawg-go
- IKEv2 via strongSwan
- Split tunneling via cgroups, packet marks and policy routing rules
- Optional CLI-only build (`--integration=cli`)

### Threading Model

- **Main GUI Thread**: Qt event loop
- **Engine Thread**: Separate `QThread` for all engine operations
- **Helper Process**: Separate OS process with elevated privileges
- **wsnet**: Internal thread pool via Boost.ASIO

Communication uses Qt signals/slots for thread-safe async operations.

## Important File Locations

**Version Management**:
- `cmake/integrations/windscribe.cmake` - Version numbers and build type (beta/guinea_pig/stable)

**Protocol Types**:
- `src/common/types/protocol.h` - Protocol enum definitions

**Helper Commands**:
- `src/common/helper/helper_commands.h` - All privileged operation command definitions

**Main Components**:
- `src/client/engine/engine.h` - Central engine orchestration
- `src/client/frontend/frontend-common/backend/backend.h` - Frontend ↔ Engine coordinator
- `src/client/frontend/gui-qml/mainwindow.h` - Main GUI window
- `src/windscribe-cli/` - `windscribe-cli` tool (entry point `main.cpp`); `backendcommander.h` connects it to the running app
- `src/client/frontend/cli/` - Headless CLI frontend, built by the `cli` integration

**Build System**:
- `CMakeLists.txt` - Root CMake configuration
- `tools/build_all.py` - Main build script (options in `tools/base/arghelper.py`)
- `cmake/integrations/` - One file per integration (brand/frontend)
- `cmake/architectures.cmake` - Platform/architecture detection
- `cmake/signing.cmake` - Code signing configuration

## Development Workflow

### Making Changes to Helper

On macOS the helper's `CFBundleVersion` is a frozen constant and needs no bump. The client decides whether to reinstall the helper by comparing the cdhash of the installed binary against the one in the app bundle. Keeping the field constant is what makes that work: it leaves the helper binary byte-identical across app versions, so bumping the app version alone does not force a helper reinstall.

### Updating Dependencies

Third-party libraries come from vcpkg. The manifest is `tools/vcpkg/vcpkg.json` (what we depend on, with features and
platforms) and `tools/vcpkg/vcpkg-configuration.json` (registry baselines). Configure installs them into
`$VCPKG_ROOT/installed-<triplet>/` (`install_vcpkg_dependencies` in `cmake/vcpkg.cmake`).

- **Ports listed under `registries` in `vcpkg-configuration.json`** (Qt, OpenSSL, curl, OpenVPN, ctrld, wstunnel, ...)
  come from [ws-vcpkg-registry](https://github.com/Windscribe/ws-vcpkg-registry). Changes there go through a pull request.
  To update one:
  1. Change `ports/<name>/` (`version`, or `port-version` for a portfile/patch-only change) and commit. Add the
     `git rev-parse HEAD:ports/<name>` tree hash to `versions/<letter>-/<name>.json`, bump `versions/baseline.json`,
     and open a PR.
  2. Before the PR merges, test the port here in either of two ways, and don't commit either change:
     - point the ws-vcpkg-registry `repository` in `tools/vcpkg/vcpkg-configuration.json` at your local registry
       checkout and its `baseline` at your local commit, or
     - set `VCPKG_OVERLAY_PORTS` to the port's folder in your registry checkout.
  3. After it merges, set the ws-vcpkg-registry `baseline` in `tools/vcpkg/vcpkg-configuration.json` to the merge
     commit on `main`. Do the same in wsnet's `vcpkg-configuration.json` if wsnet uses the port.
- **A new ws-vcpkg-registry port** must also be added to the `packages` list in `vcpkg-configuration.json`, or vcpkg
  takes it from the Microsoft registry.
- **Other ports** come from Microsoft's registry at the `default-registry` baseline. Pin one with `overrides` in
  `vcpkg.json`.
- **Triplets and the pinned vcpkg version** live in ws-vcpkg-registry (`triplets/`, `install-vcpkg/vcpkg_commit.txt`).
  After changing either, re-run `vcpkg_install.sh`/`.bat`.
- `tools/vcpkg/update_dependencies.sh`/`.bat` installs the manifest locally without a full configure.
- CI keeps built packages in a binary cache keyed by port hash, so the first CI build after a bump rebuilds the
  changed ports and everything that depends on them.

### Updating wsnet

wsnet is fetched at configure time from the tag in `GIT_TAG` in `cmake/fetch_wsnet.cmake`.

1. Open a merge request in the wsnet repository. After it merges, a maintainer tags the release
   (`MAJOR.MINOR.PATCH`); the version wsnet reports comes from the tag.
2. Set `GIT_TAG` to the new tag here.
3. If wsnet now needs a new vcpkg package, add it to `tools/vcpkg/vcpkg.json` too. wsnet's own manifest is not used
   when it is built inside this app.

To try a local wsnet checkout before tagging, point `GIT_REPOSITORY` in `cmake/fetch_wsnet.cmake` at your local
checkout and `GIT_TAG` at your local commit. Don't commit that change, and never edit the copy in
`build/<integration>/_deps/`.

### Code Signing

Signing settings are in `cmake/signing.cmake`; the certificate identities the app checks at runtime are in
`src/common/utils/executable_signature/executable_signature_defs.h`.

**Windows**: signtool with the public certificate in `tools/signing/` and a hardware token; the token password comes from
the `WINDOWS_SIGNING_TOKEN_PASSWORD` environment variable. Enabled with `--sign-app`, `--sign-installer`, `--sign-bootstrap`.

**macOS** (required):
1. Install Developer ID Application certificate in Keychain
2. Update `MACOS_CERT_TEAM_ID` in `executable_signature_defs.h`

**Linux**: `--sign-app` signs the .deb/.rpm packages with GnuPG and with the ML-DSA subkey; it needs
`LINUX_SIGNING_GPG_KEY_ID`, `LINUX_UPDATE_MLDSA_KEY` and `LINUX_UPDATE_MLDSA_SIGNED_SUBKEY` (files made by
`tools/linux-update-mldsa-keys.sh`) in the environment.

### Adding New Protocol Support

1. Create a connection class in `src/client/engine/connectionmanager/connectors/` implementing `IConnection`
2. Add protocol enum to `src/common/types/protocol.h`
3. Add helper commands to `src/common/helper/helper_commands.h` for privileged operations
4. Implement platform-specific helper handlers in `src/helper/[platform]/`
5. Update `ConnectionFactory` (`connectors/connectionfactory.cpp`) to create the new connection type
6. Add UI elements in `src/client/frontend/gui-qml/` (protocol UI: `screens/ProtocolScreen.qml`)

### Adding a New Integration (Brand)

An integration is one file, `cmake/integrations/<name>.cmake`, built with `./build_all --integration=<name>` (output in
`build/<name>/`). Everything brand-specific lives in that file or in folders it names; shared code
(`client-common`, `engine`, `frontend-common`, `src/common`, `src/helper` outside `integrations/`, root/`cmake/*.cmake`)
must not need changes. Use `windscribe.cmake` + `gui-qml.cmake` / `cli.cmake` as the reference for every variable.

1. **Integration file.** Set every variable `cmake/integration_check.cmake` requires (it fails configure on anything
   missing): versions, product names/identifiers, `WS_SETTINGS_ORG`/`WS_SETTINGS_APP`, languages, vendor, output names,
   and the per-platform lists (`WS_WIN_*`, `WS_MAC_*` bundle IDs/UID/GID, `WS_LINUX_*`/`WS_POSIX_CONFIG_DIR`).
   `WS_SUPPORTED_PLATFORMS` limits where it builds. Headless (CLI-only) integrations set `WS_HEADLESS TRUE` and
   `WS_SETTINGS_CLI`.
2. **Frontend and installer.** `FRONTEND_TYPE` picks `src/client/frontend/<type>`, `INSTALLER_TYPE` picks
   `src/installer/<type>`. A frontend uses the shared backend in `frontend-common`. Its `main` must call
   `wssettings::openOrImportStore(QString(), importer)` (importer, or `nullptr`) before anything reads settings.
3. **Settings list (required).** `WS_SETTINGS_LIST_SOURCE` is a `.cpp` defining `wssettings::integrationSettings()`:
   every setting and object field the brand has, plus fields it fixes. Anything unlisted doesn't exist for the brand.
   See `wssettings/integrationsettings.h` and `src/client/integrations/windscribe/settingslist.cpp`.
4. **Defaults (optional).** `WS_SETTINGS_DEFAULTS_FILE`: JSON keyed by `wssettings/keys.cpp` names, overriding only
   what differs from the shared defaults (objects merge field by field). Checked against the settings list by a test.
5. **Legacy importer (optional).** Only for a brand with an older client whose data must carry over.
   `WS_LEGACY_IMPORTER_DIR` names a folder whose `CMakeLists.txt` builds a library (linking `client-common`) that the
   frontend links and passes to `openOrImportStore()`. It implements `LegacyImporter` (`wssettings/legacyimport.h`):
   `importSettings`, `removeSettings`, `migrateValues` (required); `fixupStore`, `fixupIniConfig` (may be null).
   Shared readers only read current formats, so all conversion of old data belongs here. Without an importer, a first
   run starts from the integration's defaults.
6. **Helper cleanup of an older version (optional, macOS/Linux).** `WS_HELPER_OLD_VERSION_SOURCE` names a `.cpp`
   implementing `src/helper/helper-common/oldversion.h`; without it the no-op `nooldversion.cpp` is built. On Windows,
   an older firewall-on-boot value is found through `WS_WIN_LEGACY_FIREWALL_ON_BOOT_KEY` (path under `HKLM\SOFTWARE`,
   `/` between key names).
7. **Brand tests (optional).** `WS_INTEGRATION_TESTS_DIR` (client) and `WS_HELPER_INTEGRATION_TESTS_DIR` (helper) add
   folders of tests built only for this integration. Shared tests skip what the brand doesn't list
   (`SKIP_UNLESS_LISTED` etc. in `client-common/tests/listedsettings.h`), so they must pass unchanged.

### Split Tunneling Implementation

- **Windows**: WFP callout driver (`src/splittunneling/windows/`), controlled by the helper (`src/helper/windows/split_tunneling/`)
- **macOS**: Network Extension transparent proxy (`src/splittunneling/macos/`)
- **Linux**: cgroups, packet marks and policy routing via the helper (`src/helper/linux/split_tunneling/`)

Configuration managed through helper commands and engine settings.

## Log File Locations

Log paths are defined in `src/common/utils/log/paths.cpp`. Folders for the Windscribe integration:

**Windows**:
- Client: `C:\Users\<user>\AppData\Local\Windscribe\Windscribe`
- Service: the install folder (`C:\Program Files\Windscribe`)
- Installer: `C:\ProgramData\Windscribe\installer.log` (previous attempt in `installer.log.1`)
- Uninstaller: `C:\ProgramData\Windscribe\uninstaller.log` (previous run in `uninstaller.log.1`)

**macOS**:
- Client and installer: `~/Library/Application Support/Windscribe/Windscribe`
- Helper: `/Library/Logs/com.windscribe.helper.macos/`

**Linux**:
- Client: `~/.local/share/Windscribe/Windscribe`
- Helper: `/var/log/windscribe/`

## Testing

**Test Locations**:
- `tests/` folders next to the code they test, across `src/client/` (engine, client-common, frontend, integrations) and
  `src/helper/` (helper-common, per-platform, integrations)
- `src/splittunneling/macos/tests/` - macOS split tunnel extension tests
- `data/tests/` - test data (e.g. LocationsModel JSON)

Build and run them as described in Running Tests above.

## Common Pitfalls

1. **vcpkg not set up**: Install vcpkg (see Prerequisites) and set `VCPKG_ROOT`; configure fails without it. The
   dependencies themselves are installed automatically during configure
2. **IKEv2 not working**: Requires proper entitlements and provisioning profile (Windscribe-signed builds only on macOS)
3. **CMake cache issues**: Delete `build/<integration>/CMakeCache.txt` and `build/<integration>/CMakeFiles/` if experiencing configure errors
4. **Code signing failures**: Ensure certificates are properly installed and the identities in `executable_signature_defs.h` are correct
5. **Signature/path check failures on local builds**: Signature verification and path/permission/gid checks are now enforced on all builds, including local `--debug` builds. A plain local build that is unsigned (or signed with a non-Windscribe certificate) will fail these checks. Build with `--dev-mode` to disable them during development. `--dev-mode` cannot be combined with `--ci-mode` or any signing/notarization flag.

## Translating

When translating Windscribe desktop app strings, only translation text changes; never edit English source text or code.

### Files (repo root: client-desktop)
- GUI:         src/client/frontend/gui-qml/translations/ws_desktop_<lang>.ts
- Installer:   src/installer/gui/installer-gui-common/translations/windscribe_installer_<lang>.ts
- Uninstaller: src/installer/gui/windows/uninstaller/translations/windscribe_uninstaller_<lang>.rc

Languages: ar be cs de el es fa fr hi id it ja ko pl pt ru sk tr uk vi zh-CN zh-TW.

### Editing rules
- Change only the text inside <translation>/<numerusform>, or the quoted strings in the .rc files.
- Never touch <source>, <comment>, <location>, context names, attributes, or the number of messages.
- Keep XML escaping valid (&quot; &apos; &amp; &lt; &gt;).
- In .ts files, write a no-break space (and any other non-ASCII space) as its entity, e.g. &#xa0;, never the raw character.
  CI re-runs lupdate, which rewrites the raw character and fails the translation check. The zero-width non-joiner stays raw.
- Preserve exactly: placeholders (%1, %2, %n, %L1), HTML tags, \n, and & keyboard-shortcut markers.
- After editing, check each .ts file still parses:
  python3 -I -c "import xml.etree.ElementTree as E,sys;E.parse(sys.argv[1])" <file>
- Use exact-string edits. Do not run bulk find-and-replace across a file: it also rewrites <source> lines.
- Don't run lupdate/lrelease or builds.

### Register (how the app addresses the user)
Follow Microsoft's style guide for each language. The GUI and installer use the same register.

| Language | Register |
|---|---|
| ar | Modern Standard Arabic, singular "you"; requests start with يُرجى |
| be | Formal plural "Вы"; official 2008 spelling |
| cs | Formal plural "Vy" |
| de | Formal "Sie" |
| el | Formal plural "εσείς" |
| es | Informal "tú" |
| fa | "شما" with plural verbs |
| fr | "vous" |
| hi | Respectful "आप", with -ते हैं / चाहते हैं verb forms |
| id | "Anda" |
| it | Informal "tu" |
| ja | Polite です/ます |
| ko | 합니다 for statements, -세요 for requests (-십시오 only in legal text) |
| pl | Informal "ty"; capitalise user pronouns (Ty, Twój) as Microsoft's Polish guide requires |
| pt | Portugal Portuguese, formal third person; never "você"/"tu" or Brazilian forms |
| ru | Formal plural "Вы"; write е, not ё (except where needed, e.g. "всё") |
| sk | Formal plural "Vy" |
| tr | Formal "siz" |
| uk | Formal plural "Ви" |
| vi | "bạn" |
| zh-CN | Informal 你 |
| zh-TW | Formal 您; Taiwan terms; 「」 quotes |

Infinitive or noun labels on buttons are neutral and fine in any register.

### Tone and wording
- Don't assume the user's gender. Reword neutrally (formal plural, infinitives, impersonal forms).
  Arabic: masculine-singular commands are fine, but words describing the user must be neutral.
- The app never speaks as "I". Use "we" only where the English does. Checkboxes the user ticks
  ("I have backed up…") stay in the first person.
- Status values read as states (Connected, On, Off); buttons read as actions (Connect, Turn on).
- Quit and Log Out must be different words in every language.
- English: buttons say "Log In"/"Log Out"; in sentences the verb is "log in"; "login" is a noun only.

### Terminology
- Use Microsoft's terminology for UI terms (sign in/out, exit/quit, account, settings, firewall, etc.).
  Download it as .tbx from
  https://download.microsoft.com/download/b/2/d/b2db7a7c-8d33-47f3-b2c1-ee5e6445cf45/MicrosoftTermCollection.zip
  Check each term there; don't guess or pick whatever is most common in the file.
- Use one translation per English term across all three files of a language. If you add a new string,
  search the existing catalog first and reuse its wording.

### Never translate
- Brand and product names, always in Latin script: Windscribe, WireGuard, AmneziaWG, OpenVPN,
  R.O.B.E.R.T., Windows, macOS. "Pro" stays "Pro".
- Command and option names (windscribe-cli …, ignoresslerrors, -help) and WireGuard config keys
  (Interface, PrivateKey, Peer, …).
- Qt key names such as "Alt+Left": Qt parses them.
- File-dialog filters must keep ASCII parentheses: "Text files (*.txt)", never full-width （*.txt）.

### Language-specific
- Turkish puts the percent sign before the number: write "%%1". Qt renders it as "%45".
- Arabic and Persian placeholders stay "%1"; never use the Arabic percent sign "٪1".
- Follow each language's typography: French no-break space before : ; ? ! and inside « »;
  Persian zero-width non-joiner (می‌, ‌ها); Arabic/Persian ، and ؟; CJK full-width punctuation;
  Greek ; as the question mark.

### Space limits
- Status badges (ON/OFF, WINDOWS ONLY, EXCLUSIVE, etc.) use the full native word if it fits.
  Never abbreviate WINDOWS to WIN. If something doesn't fit, use shorter wording or a loanword,
  and ask before abbreviating.
- Before shortening anything for space, measure it with the app's real fonts and layout (fonts in
  src/client/frontend/gui-qml/fonts). The default UI font is IBM Plex Sans; many titles use Mona Sans;
  badges use Orbitron. Many widths depend on the language (e.g. the Preferences sidebar grows to fit
  its text). Read the QML before assuming a width.

### Report
For each file: the number of strings changed, and every string you deliberately left unchanged with the reason.
Flag anything you were unsure about instead of guessing.

## Contributing

This is a mirror of Windscribe's internal repository. Before submitting PRs, discuss changes via GitHub issues to ensure alignment with internal development and avoid duplicate work. See `CONTRIBUTING.md` for details.
