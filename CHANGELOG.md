# Changelog

All notable changes to the ZERO-002-RTX kernel are documented here.

## [Unreleased]

### Changed

- Repository renamed to `JGRyuuTB/ZERO-002-RTX-Kernel`.
- Uname spoof renamed to ZeroTwo with identical behaviour:
  `kernel/zerotwo_uname.c`, `scripts/apply-zerotwo-uname.py`, `scripts/zerotwo-uname.sh`,
  `/proc/zerotwo_uname`, `ZEROTWO_UNAME_DEFAULT`, `ZEROTWO_UTS_RELEASE`.
- Default `CONFIG_LOCALVERSION` in the defconfig is now `-ZERO-002-RTX` (the workflow still
  overrides it with `kernel_name`).
- Single build workflow `Build-Kernel.yaml` for Vanilla and BakaSU; the old
  `Build-Vanilla.yaml` and `Build-BakaSU.yaml` were removed.

[Unreleased]: https://github.com/JGRyuuTB/ZERO-002-RTX-Kernel/commits/main
