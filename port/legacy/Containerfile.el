ARG IMAGE=rockylinux:8
FROM ${IMAGE}
ARG TARGET=el8
# Keep the historical filename; targets now include Ubuntu and Debian too.
COPY port/ci/targets.json /opt/diagnostic/port/ci/targets.json
COPY port/ci/bootstrap-el7.sh /opt/diagnostic/port/ci/bootstrap-el7.sh
COPY port/legacy/legacy_targets.py port/legacy/prepare-display.sh /opt/diagnostic/port/legacy/
RUN OCTOOL_DISPOSABLE_CONTAINER=1 bash /opt/diagnostic/port/legacy/prepare-display.sh "$TARGET"
COPY port/ci/window-probe.c /tmp/window-probe.c
RUN gcc -std=c11 -O2 -Wall -Wextra -Werror /tmp/window-probe.c -lX11 -o /usr/local/bin/window-probe
COPY port/legacy/capture-window.c /tmp/capture-window.c
RUN gcc -std=c11 -O2 -Wall -Wextra -Werror /tmp/capture-window.c -lX11 -o /usr/local/bin/capture-window
COPY port/legacy/cpu-id.c /tmp/cpu-id.c
RUN gcc -std=c11 -O2 -Wall -Wextra -Werror /tmp/cpu-id.c -o /usr/local/bin/cpu-id
COPY port/legacy/smoke.py /opt/diagnostic/port/legacy/smoke.py
USER 10001
ENV HOME=/home/smoke XDG_RUNTIME_DIR=/tmp/legacy-xdg
ENTRYPOINT ["python3", "/opt/diagnostic/port/legacy/smoke.py"]
