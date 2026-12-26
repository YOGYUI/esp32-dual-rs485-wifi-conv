#!/usr/bin/env bash
# install_sdk.sh
# author: seung hee, lee
# description: initialize the esp-idf submodule and install the ESP32-C5 toolchain
# usage: bash scripts/install_sdk.sh

set -e

project_path="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# system packages required by esp-idf
if [[ "$OSTYPE" == "darwin"* ]]; then
    brew install cmake ninja dfu-util ccache
else
    sudo apt-get update
    sudo apt-get install -y \
      git wget flex bison gperf python3 python3-pip python3-venv cmake \
      ninja-build ccache libffi-dev libssl-dev dfu-util libusb-1.0-0
fi

# esp-idf version is pinned by the submodule commit
git -C "${project_path}" submodule update --init --recursive --depth 1 esp-idf

# ignore any other esp-idf environment activated in the current shell
unset IDF_PATH IDF_PYTHON_ENV_PATH
bash "${project_path}/esp-idf/install.sh" esp32c5
