# Firmware license coverage

This bundle covers the reviewed ESP-IDF **5.3.6** source/header and prebuilt
inputs used by the native application and its bootloader, including linked
members that the linker later discards. `coverage.json` pins every reviewed
input hash and its license evidence. `linked-source-notices.txt` preserves the
actual file-level copyright and license comments, including historical license
alternatives. Canonical full texts accompany those notices. The surrounding
application uses Apache-2.0; font data remains OFL-1.1.

Mbed TLS uses its Apache-2.0 alternative, and wpa_supplicant uses BSD. GCC13.2
runtime code uses GPLv3 with the GCC Runtime Library Exception3.1; the native
target uses an eligible GCC compilation process. LLVM PSTL headers retain the
Apache/LLVM exception. Newlib and Xtensa/Tensilica/Cadence notices are retained
separately. These licenses do not relicense the application as GPL.

The converted Mozilla CA store uses MPL-2.0. Its exact input is
[`forearm-roots.pem`](../esp-idf-5.3.6/ca-source/forearm-roots.pem), copied
verbatim from [Espressif's 5.3 branch update](https://github.com/espressif/esp-idf/commit/185d88c1d304b3308282a8808a05aa7c21ffd8ce)
with SHA-256 `fa0df1a0f27229fc469ca1bc3a63c846acb6516d015d134deda55ea9dca44319`.
The public PEM remains available under MPL-2.0. The ESP-IDF 5.3.6 generator
converts it to subject/public-key records. The audit independently derives the
binary records from the PEM and checks the emitted bundle and assembly. This
configuration disables default and deprecated certificate inputs.

After the **final** build, run:

```sh
python3 tools/audit_firmware_licenses.py --build-dir PATH --output license-audit.json
```

The audit returns nonzero and `complete:false` for missing/changed/unreviewed
inputs or notices, stale source/header objects, a partial build, an unsupported
SDK, or unreviewed certificate inputs. It resolves source candidates from both compile
databases and obtains actual included headers through Ninja dependency data.
Prebuilt archives and standalone runtime objects require exact reviewed hashes.
Five toolchain inputs also have explicit Linux-amd64 variants from the official
`esp-13.2.0_20250707` package. Their per-file hashes and checksum-verified package
provenance are recorded in `coverage.json` and `provenance.json`; the original
macOS hashes remain approved. Unlisted hashes and other files receive no such
approval. The report identifies any reviewed variant used by that build.
Its report contains portable paths and exact application/bootloader hashes.
Distribute the report, root LICENSE/NOTICE, THIRD_PARTY_NOTICES.md, and this
complete LICENSES tree with firmware. Never use a report for another binary.

To prepare an update, use `tools/review_firmware_license_inputs.py --build-dir
PATH --output candidate.json`. This generates a **candidate**, not release
approval. Review new source origins, every license exception and alternative,
copyright/comment changes, prebuilt provenance, public CA sources, and full
texts. Only then promote the reviewed catalog with `review_status:"approved"`.
The final audit still must pass; catalog review does not approve a stale image.
The tools perform no network access or device/credential access.
