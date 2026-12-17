#!/bin/bash -e

# Copyright 2020 Google LLC

if [[ $(uname) != "Darwin" ]]; then
    echo "Unsupported platform, iOS can only be build on a MacOS machine."
    exit 1
fi

if [[ -z $(which cmake) ]]; then
    echo "Error, cmake is not installed or is not in the PATH."
    exit 1
fi

if [[ -z $(which python3) ]]; then
    echo "Error, python3 is not installed or is not in the PATH."
    exit 1
else
    if ! $(echo "import absl"$'\n'"import google.protobuf" | python3 - 2> /dev/null); then
	echo "Installing python packages."
	script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
	set -x
	python3 -m pip install --require-hashes -r "${script_dir}/requirements.txt"
	set +x
    fi
fi

if [[ -z $(which xcodebuild) || -z $(which xcode-select) ]]; then
    echo "Error, Xcode command line tools not installed."
    exit 1
fi

if [[ -z $(xcode-select -p) || ! -d  $(xcode-select -p) ]]; then
    echo "Error, no Xcode version selected. Use 'xcode-select' to select one."
    exit 1
fi

if [[ -z $(which swift) ]]; then
    echo "Error, swift compiler not installed or not in PATH."
    exit 1
fi

