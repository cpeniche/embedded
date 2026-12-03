# syntax=docker/dockerfile:1
#
# Zephyr v4.5.0 + ESP32 development image.
#
# podman build -t zephyr:v4.5-esp32 --build-arg USERNAME=vscode --progress plain --format=docker -f Dockerfile ./
#
#   - Zephyr is pinned with ZEPHYR_VERSION (west init --mr) so rebuilds are reproducible
#     instead of picking up whatever is on main that day.
#   - Toolchains (Zephyr SDK 1.0.x):
#       xtensa-espressif_esp32_zephyr-elf    ESP32
#       xtensa-espressif_esp32s3_zephyr-elf  ESP32-S3
#       riscv64-zephyr-elf                   ESP32-C3 / C6 / H2
#       arm-zephyr-eabi                      Arm targets (nRF, STM32)
#     Override with --build-arg ZEPHYR_TOOLCHAINS="..." to trim or extend.
#   - Espressif binary blobs (Wi-Fi/BT/PHY libs) are fetched with `west blobs fetch`.
#   - esptool comes from `west packages pip --install` (Zephyr's Python requirements).
#   - OpenOCD: Espressif's fork (openocd-esp32) is installed in ~/openocd-esp32 for ESP32
#     flashing/debugging (Zephyr's esp32 boards expect it). Build with
#     -DOPENOCD=/home/<user>/openocd-esp32/bin/openocd so west uses it instead of the
#     Zephyr SDK's generic OpenOCD, which is kept for Arm targets.
#   - udev rules are not installed here (udev does not run in the container); install
#     udev/60-openocd.rules on the host so debug probes are accessible through /dev.
#   - west update uses --narrow with a shallow fetch; run `git fetch --unshallow` inside a
#     module if you need its full history.

FROM ubuntu:24.04

SHELL ["/bin/bash", "-c"]
USER root

ARG USERNAME
ARG UID=1000
ARG GID=$UID
ARG ZEPHYR_VERSION="v4.5.0"
ARG ZEPHYR_TOOLCHAINS="xtensa-espressif_esp32_zephyr-elf xtensa-espressif_esp32s3_zephyr-elf riscv64-zephyr-elf arm-zephyr-eabi"
ARG COMPILATION_TOOLS="cmake ninja-build gperf ccache device-tree-compiler wget"
ARG VERSION_CONTROL_UTILITIES="git wget curl file gdisk uuid-runtime"
ARG PYTHON_UTILITIES="python3-dev python3-pip python3-setuptools python3-venv pipx"
ARG SYSTEM_UTILITIES="build-essential gcc g++ libusb-1.0-0 sudo ca-certificates locales usbutils minicom vim"

ENV PIP_NO_CACHE_DIR=1

RUN apt-get update && apt-get upgrade -y && apt-get install -y --no-install-recommends \
        ${COMPILATION_TOOLS} ${VERSION_CONTROL_UTILITIES} ${PYTHON_UTILITIES} ${SYSTEM_UTILITIES} \
    && rm -rf /var/lib/apt/lists/*

# Make Python's requests use the system CA bundle (west sdk install calls the GitHub API).
ENV SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt
ENV REQUESTS_CA_BUNDLE=/etc/ssl/certs/ca-certificates.crt

# ubuntu:24.04 ships an "ubuntu" user/group at uid/gid 1000; remove it to free the ids.
RUN userdel -r ubuntu 2>/dev/null; if getent group ubuntu >/dev/null; then groupdel ubuntu; fi

RUN groupadd -g ${GID} ${USERNAME} \
    && useradd --uid $UID --gid $GID -m $USERNAME \
    && usermod -aG dialout,plugdev $USERNAME \
    && echo $USERNAME ALL=\(root\) NOPASSWD:ALL > /etc/sudoers.d/$USERNAME \
    && chmod 0440 /etc/sudoers.d/$USERNAME

RUN localedef -i en_US -c -f UTF-8 -A /usr/share/locale/locale.alias en_US.UTF-8
ENV LANG=en_US.UTF-8
ENV LANGUAGE=en_US:en
ENV LC_ALL=en_US.UTF-8

USER $USERNAME
WORKDIR /home/$USERNAME
ENV PATH=/home/$USERNAME/.local/bin:/home/$USERNAME/.local/share/pipx/venvs/west/bin:$PATH

RUN pipx install west && pipx ensurepath
RUN west init --mr ${ZEPHYR_VERSION}
RUN west config manifest.project-filter -- -hal_adi,-hal_afbr,-hal_ambiq,-hal_atmel,-hal_bouffalolab,-hal_ethos_u,-hal_gigadevice,-hal_infineon,-hal_microchip,-hal_nuvoton,-hal_nxp,-hal_openisa,-hal_quicklogic,-hal_realtek,-hal_renesas,-hal_rpi_pico,-hal_sifli,-hal_silabs,-hal_tdk,-hal_ti,-hal_wch,-hal_wurthelektronik,-percepio,-segger
RUN west update --narrow -o=--depth=1
RUN west packages pip --install
RUN west zephyr-export
RUN west sdk install -b /home/$USERNAME -t ${ZEPHYR_TOOLCHAINS}
RUN west blobs fetch hal_espressif

# Espressif's OpenOCD fork (ESP32 JTAG / built-in USB-JTAG debugging)
ARG OPENOCD_ESP32_VERSION="0.12.0-esp32-20260831"
RUN curl -fsSL https://github.com/espressif/openocd-esp32/releases/download/v${OPENOCD_ESP32_VERSION}/openocd-esp32-linux-amd64-${OPENOCD_ESP32_VERSION}.tar.gz \
        | tar -xz -C /home/$USERNAME \
    && /home/$USERNAME/openocd-esp32/bin/openocd --version
