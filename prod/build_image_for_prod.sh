#!/bin/bash

# Exit immediately if a command exits with a non-zero status
set -e

if [ "$#" -lt 1 ]; then
    echo "Error: No tag name supplied."
    echo "Usage: $0 <tag_name>"
    exit 1
fi

# Define configuration variables
IMAGE_NAME="doradd_rr_opt"
IMAGE_NAME="multicore_prog_fp"
REGISTRY="doocksxi95" # Change to your Docker Hub or private registry
# VERSION=$(git rev-parse --short HEAD 2>/dev/null || date +%Y%m%d%H%M)
VERSION="$1"
TAG="${REGISTRY}/${IMAGE_NAME}:${VERSION}"
# LATEST_TAG="${REGISTRY}/${IMAGE_NAME}:latest"

echo "🔨 Building Docker image: ${TAG}..."

# Get directory of the script
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Build the Docker image
# --pull forces Docker to check for newer base image versions
docker build --pull -f "${SCRIPT_DIR}/dockerfile" -t "${TAG}" "${SCRIPT_DIR}/.."

echo "✅ Build completed successfully!"

# Optional: Uncomment below to automate pushing to a registry
# echo "🚀 Pushing images to registry..."
# docker push "${TAG}"
# docker push "${LATEST_TAG}"

# docker tag local-image:tagname multicore_prog_fp:tagname
# docker push doocksxi95/multicore_prog_fp:tagname
# Make sure to replace tagname with your desired image repository tag.