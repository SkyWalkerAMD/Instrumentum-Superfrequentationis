# Qt desktop file-dialog regression

This Qt 5 test plugin drives the shipped Linux desktop executable through its application menus and file choosers. The default fixture set exercises all six platforms. The additional sets below cover every fixture added or changed in rounds one through four. Each run logs the Qt platform, dialog title, entered path, whether Open is enabled, and the value or import error displayed by the panel.

Build the plugin in a disposable Linux x86_64 guest with Qt 5 Widgets and Qt Test development files. Use a project-local build directory. Set `root` to the checkout and `bundle` to the extracted desktop bundle containing `octool` and the `fixtures` directory.

```sh
root=$(pwd)
bundle="$root/dist/six-platform-panel-recovery-269cc5f"
qa="$root/.tmp-codex/qt-board-file-dialog"
mkdir -p "$qa/build" "$qa/plugins/styles" "$qa/tmp"
export TMPDIR="$qa/tmp" TMP="$qa/tmp" TEMP="$qa/tmp"
cd "$qa/build"
qmake "$root/analysis/tools/qt-board-file-dialog/driver.pro" "DESTDIR=$qa/plugins/styles"
make -j2
```

The recorded runs used Xvfb at 1440 × 1000 with 24-bit color, UID 65534, DejaVu Sans and separate empty settings directories. Run the executable under an ordinary user in an X11 session, or set `DISPLAY` to the guest's software X server.

```sh
for run in A B
do
    state=$(mktemp -d "$qa/run-$run-XXXXXX")
    mkdir -p "$state/config" "$state/runtime"
    chmod 700 "$state/runtime"
    LC_ALL=C.UTF-8 QT_QPA_PLATFORM=xcb QT_STYLE_OVERRIDE=SixQA \
        QT_PLUGIN_PATH="$qa/plugins" SIX_DIALOG_RUN="$run" SIX_FIXTURE_DIR="$bundle/fixtures" \
        HOME="$state" XDG_CONFIG_HOME="$state/config" XDG_RUNTIME_DIR="$state/runtime" \
        "$bundle/octool"
done
```

`DRIVER-TIMEOUT` records the chooser state before a file is returned to the panel. `PRODUCT-OUTPUT-MISMATCH` records a different displayed value after the chooser accepted a file. The default set emits six `LOADED` lines and exits zero.

For the third six-platform desktop bundle, set `SIX_DIALOG_SET=round3`. The four board captures cover W790 FAON/EHV Apply, the W890 EHV controller, the WRX90E EC grid and the complete TRX50 refresh with its hidden CLK0. The driver then opens the Z790 kmod timing snapshot. For X870E it selects the ordered HOB list, opens the raw PM table and selects row 2. It checks the displayed PM byte offset, unmodified word and original PEI cell text.

Set `SIX_DIALOG_SET=round2` when running the second six-platform desktop bundle. This mode opens W790 load lines, both W890 voltage domains, WRX90E first Apply, TRX50 rejected writes, Z790 mailbox and MMIO tPPD, and the X870E host/SMU pair. The X870E comparison opens the local SMU capture first and the host configuration second, for a total of seven file selections. The bundle includes both raw binary inputs. To reproduce them from a checkout, expand `analysis/fixtures/granite-shaper-upload-local.qz` and `granite-shaper-upload-host.qz` with Qt `qUncompress`, or with Python `zlib.decompress(data[4:])`. Name the output files `x870e-smu-local.bin` and `x870e-host.bin`.

For R4, set `SIX_DIALOG_SET=round4` and point `SIX_FIXTURE_DIR` at the checkout's `analysis/fixtures` directory. The driver opens ten motherboard captures, both Z790 timing snapshots, the two-file X870E target-row comparison and the two-file APOB descriptor comparison. Each run requires 16 accepted file selections and 14 matching displays. The guest must provide an X server and the Qt xcb platform plugin. Use separate empty `HOME`, `XDG_CONFIG_HOME`, and `XDG_RUNTIME_DIR` directories for every run.

`SIX_DIALOG_SET=earlier-samples` checks the remaining R1–R3 inputs, including the waiting TRX50 refresh, a truncated W890 capture and two native replay reports opened as invalid board captures. It also checks the single-target HOB, the reversed save-area layout and the offline MP5 comparison. From the checkout run `python3 analysis/tools/qt-board-file-dialog/prepare-fixtures.py "$qa/fixtures"` and use that directory as `SIX_FIXTURE_DIR` for all five sets. The script expands four Qt-compressed captures, verifies the raw bytes and provides the independent 60-byte simulated MP5 table. The additional set opens 19 files, matches 14 displays and verifies three rejections per configuration.
