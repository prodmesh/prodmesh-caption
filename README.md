# ProdMesh Caption — private beta preparation
Local multi-channel captions with a read-only LAN API. The current speech backend requires macOS 26; the first proposed support target is Apple silicon.
Other builds capture/test only and must not be represented as working transcription.

On a development Mac: `bash build.sh`. Open `build/ProdMeshCaption.app` through Finder and select a local input.
For a private candidate: `bash tools/package-private-macos.sh`. It audits arm64 dependencies including PortAudio and runs the shipped binary's selftest with a clean environment.
This is ad-hoc signed, not notarized or publicly released. No automatic updater.
See [API](docs/api.md), [acceptance](docs/BETA-ACCEPTANCE.md) and [license proposal](docs/LICENSE-PROPOSAL.md).
