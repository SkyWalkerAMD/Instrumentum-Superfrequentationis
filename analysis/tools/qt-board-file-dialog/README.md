# Qt desktop file-dialog regression

This Qt 5 test plugin drives the shipped Linux desktop executable. It opens each of the six simulated fixtures through the application menu and its file chooser, checks the selected file and the displayed field, and exits with a process result. Each run logs the dialog title, the absolute file that was pasted, the enabled Open button and the value the panel displayed.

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
        XDG_CONFIG_HOME="$state/config" XDG_RUNTIME_DIR="$state/runtime" \
        "$bundle/octool"
done
```

`DRIVER-TIMEOUT` records the chooser state before a file is returned to the panel. `PRODUCT-OUTPUT-MISMATCH` records a different displayed value after the chooser accepted a file. A complete run emits six `LOADED` lines and exits zero.
