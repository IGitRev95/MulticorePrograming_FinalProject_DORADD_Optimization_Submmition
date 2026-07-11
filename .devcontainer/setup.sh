#!/bin/bash
# Ensure the script exits if a command fails
set -e 

echo "Running environment setup..."

sudo apt-get update
sudo apt-get install -y pkg-config libssl-dev clang libclang-dev build-essential ninja-build cmake cpufrequtils htop python3-pip m4
pip install numpy