# Contributing

Thanks for taking a look at Mobile Gaussian Splatting.

This plugin is early and mobile-focused, so useful contributions usually include one or more of:

- Android device model and GPU information.
- Source asset format and splat count.
- Clear screenshots or screen recordings.
- `mobilegs_session_journal.txt`.
- `mobilegs_run_summary.txt`.
- Runtime override settings used during the test.

## Development

Generated Unreal folders are intentionally ignored:

- `Binaries/`
- `Intermediate/`
- `Saved/`
- packaged Android output

Please keep commits focused. Renderer changes, importer changes, and profiling scripts are easier to review when separated.

## Reporting Visual Issues

Gaussian splatting artifacts can come from import decode, covariance projection, alpha/compositing, sorting, spherical harmonics, or mobile budget policy. When possible, compare against a reference viewer and include:

- the source format, such as PLY, SOG, or SPZ
- whether spherical harmonic bands are present
- the approximate splat count
- the runtime override file
- Android device screenshots
- MobileGS journal and run summary

## License

By contributing, you agree that your contributions are provided under the MIT license used by this repository.
