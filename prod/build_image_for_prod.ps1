# Exit immediately if a command exits with a non-zero status
$ErrorActionPreference = "Stop"

# Check if a tag name was supplied
if ($args.Count -lt 1) {
    Write-Host "Error: No tag name supplied." -ForegroundColor Red
    Write-Host "Usage: .\build.ps1 <tag_name>" -ForegroundColor Yellow
    exit 1
}

# Define configuration variables
$ImageName = "multicore_prog_fp"
$Registry = "doocksxi95" # Change to your Docker Hub or private registry
$Version = $args[0]
$Tag = "${Registry}/${ImageName}:${Version}"
# $LatestTag = "${Registry}/${ImageName}:latest"

Write-Host "🔨 Building Docker image: ${Tag}..." -ForegroundColor Cyan

# Get directory of the script
$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path

# Build the Docker image
# --pull forces Docker to check for newer base image versions
docker build --pull -f "$ScriptDir/dockerfile" -t $Tag "$ScriptDir/.."

Write-Host "✅ Build completed successfully!" -ForegroundColor Green

# Optional: Uncomment below to automate pushing to a registry
# Write-Host "🚀 Pushing images to registry..."
# docker push $Tag
# docker push $LatestTag