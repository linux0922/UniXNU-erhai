# Desktop USB companion sources

These are the Erhai board sources used to rebuild the local-UFS USB companion.
The controller glue adapts UniXNU/QcomDwc3 at `e4efe95`. The VerifiedRoot
adapter uses the kernel SHA-256 and RSA verification APIs. Licensing notices
for the retained sources are in this directory.

The three patches apply to the matching prepared ArmCpu and NativeHidInput
sources and to this repository's SM8750 RPMh source. The USB ABI header and
bindings are produced from the user's local, pinned 21H461 original kernelcache.
The touch firmware and signed root manifests are also supplied by the builder.
