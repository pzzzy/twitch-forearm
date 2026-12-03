#!/usr/bin/env python3
"""Fail-closed license inventory for the exact linked firmware and bootloader.

This checks reviewed source/header and prebuilt-runtime hashes, not merely a
component-name allowlist. It performs no network access and never reads NVS,
flash backups, credentials, or arbitrary .local files. Run after the final build.
"""
from __future__ import annotations

import argparse
from collections import defaultdict
import hashlib
import json
from pathlib import Path
import re
import shlex
import struct
import subprocess

PROJECT = Path(__file__).resolve().parents[1]
CATALOG = PROJECT / "LICENSES/firmware-5.3.6/coverage.json"
CUSTOM_CA_SOURCE = "LICENSES/esp-idf-5.3.6/ca-source/forearm-roots.pem"
CUSTOM_CA_CONFIG_PATH = "../" + CUSTOM_CA_SOURCE
CUSTOM_CA_INPUT = "project/" + CUSTOM_CA_SOURCE
CUSTOM_CA_BUNDLE = "build/esp-idf/mbedtls/x509_crt_bundle"


def certificate_bundle_bytes(pem: bytes) -> bytes:
    """Independently reproduce the pinned ESP-IDF subject/key bundle format.

    Never import or execute a build tree's possibly unreviewed generator. Its
    exact bytes are separately inventoried and compared with reviewed hashes.
    """
    try:
        from cryptography import x509
        from cryptography.hazmat.primitives import serialization
    except ImportError as error:
        raise AuditError("certificate verification requires cryptography") from error
    blocks = re.findall(rb"-----BEGIN CERTIFICATE-----\r?\n.*?-----END CERTIFICATE-----", pem, re.S)
    if (not blocks or len(blocks) != pem.count(b"-----BEGIN CERTIFICATE-----") or
            len(blocks) != pem.count(b"-----END CERTIFICATE-----") or len(blocks) > 65535):
        raise AuditError("certificate source has invalid PEM boundaries")
    try:
        certificates = [x509.load_pem_x509_certificate(block) for block in blocks]
        certificates.sort(key=lambda certificate: certificate.subject.public_bytes())
        output = bytearray(struct.pack(">H", len(certificates)))
        for certificate in certificates:
            subject = certificate.subject.public_bytes()
            key = certificate.public_key().public_bytes(
                serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo)
            output.extend(struct.pack(">HH", len(subject), len(key)))
            output.extend(subject)
            output.extend(key)
    except (ValueError, OverflowError, struct.error) as error:
        raise AuditError("certificate source could not be encoded") from error
    return bytes(output)


def embedded_certificate_bytes(assembly: str) -> bytes:
    """Read only the literal-byte representation produced by pinned IDF5.3.6."""
    matches = re.findall(r"^_binary_x509_crt_bundle_start:[^\n]*\n(.*?)"
                         r"^\.global _binary_x509_crt_bundle_end\s*$", assembly, re.M | re.S)
    if len(matches) != 1:
        raise AuditError("generated certificate assembly has no unique byte payload")
    output = bytearray()
    for line in matches[0].splitlines():
        if not line.strip():
            continue
        match = re.fullmatch(r"\.byte (0x[0-9a-fA-F]{2}(?:, 0x[0-9a-fA-F]{2})*)", line)
        if not match:
            raise AuditError("generated certificate assembly has unreviewed directives")
        output.extend(int(value, 16) for value in match[1].split(", "))
    lengths = re.findall(r"^x509_crt_bundle_length:\s*\n\.long ([0-9]+)\s*$", assembly, re.M)
    if len(lengths) != 1 or int(lengths[0]) != len(output):
        raise AuditError("generated certificate assembly length differs")
    return bytes(output)


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


class AuditError(Exception):
    pass


def compile_paths(command: dict, build: Path) -> tuple[Path, Path]:
    """Resolve compilation-database paths without executing command text.

    CMake versions differ on whether ``output`` is absolute, and that field is
    optional in the compilation-database format. All relative paths belong to
    the entry's working directory, not the audit process's working directory.
    """
    directory = Path(command["directory"])
    if not directory.is_absolute():
        directory = build / directory
    directory = directory.resolve()

    output = command.get("output")
    if not output:
        arguments = command.get("arguments")
        if arguments is None:
            arguments = shlex.split(command["command"])
        if not isinstance(arguments, list) or not all(isinstance(arg, str) for arg in arguments):
            raise AuditError("compile database arguments are not a string array")
        outputs = []
        index = 0
        while index < len(arguments):
            argument = arguments[index]
            if argument in ("-o", "--output"):
                index += 1
                if index >= len(arguments):
                    raise AuditError("compile database output option has no value")
                outputs.append(arguments[index])
            elif argument.startswith("--output="):
                outputs.append(argument.partition("=")[2])
            elif argument.startswith("-o") and len(argument) > 2:
                outputs.append(argument[2:])
            index += 1
        if len(outputs) != 1 or not outputs[0]:
            raise AuditError("compile database must identify exactly one object output")
        output = outputs[0]

    def resolve(value):
        path = Path(value)
        return (path if path.is_absolute() else directory / path).resolve()

    source, output_path = resolve(command["file"]), resolve(output)
    if not output_path.is_relative_to(build):
        raise AuditError("compile database object output is outside the selected build")
    return source, output_path


class Inputs:
    def __init__(self, build: Path, sdk: Path | None = None):
        self.build = build.resolve()
        description = json.loads((self.build / "project_description.json").read_text())
        self.description = description
        self.sdk = (sdk or Path(description["idf_path"])).resolve()
        compiler = Path(description["c_compiler"]).resolve()
        self.toolchain = compiler.parent.parent
        self.paths: dict[str, Path] = {}
        self.archives: dict[str, dict] = {}
        self.objects: list[dict] = []
        self.missing: list[str] = []
        self.stage = "build description"
        self.ca_bundles: list[dict] = []

    def normalized(self, path: Path) -> str:
        path = path.resolve()
        for prefix, root in (("sdk", self.sdk), ("toolchain", self.toolchain),
                             ("build", self.build), ("project", PROJECT)):
            if path.is_relative_to(root):
                if prefix == "project" and path.relative_to(root).parts[0] == ".local":
                    raise AuditError("input is outside the explicitly selected SDK/build roots")
                return prefix + "/" + path.relative_to(root).as_posix()
        raise AuditError("input outside the approved project/SDK/toolchain roots")

    def add(self, path: Path) -> str:
        path = path.resolve()
        name = self.normalized(path)
        if not path.is_file():
            self.missing.append("input missing: " + name)
        else:
            self.paths[name] = path
        return name

    def digest(self, name: str) -> str:
        data = self.paths[name].read_bytes()
        if name.startswith("build/") and name != CUSTOM_CA_BUNDLE:
            # Generated assembly has .incbin absolute build paths. Normalize
            # only approved roots so identical clean builds remain portable.
            for root, marker in ((self.sdk, "<sdk>"), (self.toolchain, "<toolchain>"),
                                 (self.build, "<build>"), (PROJECT, "<project>")):
                data = data.replace(str(root).encode(), marker.encode())
        return hashlib.sha256(data).hexdigest()

    def collect_build(self, build: Path, image: str, map_name: str):
        build = build.resolve()
        mapping = defaultdict(list)
        output_mapping = {}
        self.stage = image + " compile database"
        commands = json.loads((build / "compile_commands.json").read_text())
        for command in commands:
            source, output = compile_paths(command, build)
            relative = output.relative_to(build).as_posix()
            mapping[output.name].append((relative, source, output))
            output_mapping[relative] = (source, output)

        self.stage = image + " Ninja dependency evidence"
        deps_process = subprocess.run(["ninja", "-t", "deps"], cwd=build,
                                      capture_output=True, text=True, check=True)
        dependencies = {}
        key = None
        for line in deps_process.stdout.splitlines():
            if line and not line.startswith(" "):
                key = line.split(": #deps", 1)[0]
                dependencies[key] = []
                if "(STALE)" in line:
                    # Only used objects are checked below; unused stale build
                    # products are not evidence for the final firmware.
                    dependencies[key].append(None)
            elif key and line.startswith("    "):
                dependency = Path(line.strip())
                dependencies[key].append((dependency if dependency.is_absolute() else build / dependency).resolve())

        def collect_object(relative, source, output):
            self.add(source)
            if relative not in dependencies:
                self.missing.append("dependency evidence missing: " + self.normalized(output))
                return
            for dependency in dependencies[relative]:
                if dependency is None:
                    self.missing.append("stale dependency evidence: " + self.normalized(output))
                    continue
                self.add(dependency)
                if dependency.is_file() and output.is_file() and dependency.stat().st_mtime_ns > output.stat().st_mtime_ns:
                    self.missing.append("unbuilt source/header: " + self.normalized(dependency))

        self.stage = image + " link map and dependencies"
        map_file = build / map_name
        text = map_file.read_text()
        # This conservative set includes linked members later discarded by GC.
        # Including their notices is safe; omitting a loaded member is not.
        header = text.split("Discarded input sections", 1)[0]
        members = sorted(set(re.findall(r"^([^\s]+\.a)\(([^)]+)\)", header, re.M)))
        if not members:
            raise AuditError("link map has no archive-member evidence")
        for archive_name, member in members:
            archive_path = Path(archive_name)
            if not archive_path.is_absolute():
                archive_path = build / archive_path
            archive_path = archive_path.resolve()
            archive_key = self.normalized(archive_path)
            record = self.archives.setdefault(archive_key, {"path": archive_key, "sha256": sha256(archive_path),
                                                         "images": [], "members": []})
            if image not in record["images"]:
                record["images"].append(image)
            sources = []
            if archive_path.is_relative_to(build):
                parent = archive_path.parent.relative_to(build).as_posix() + "/"
                matches = [entry for entry in mapping[member] if entry[0].startswith(parent)]
                if not matches:
                    self.missing.append("unresolved archive member: " + archive_key + "(" + member + ")")
                for relative, source, output in matches:
                    collect_object(relative, source, output)
                    sources.append(self.normalized(source))
            else:
                # Prebuilt SDK and runtime archives must match a reviewed hash.
                self.add(archive_path)
            entry = {"name": member, "sources": sorted(set(sources))}
            if entry not in record["members"]:
                record["members"].append(entry)

        # Startup/runtime objects and the generated ELF source are not archives.
        standalone = sorted(set(re.findall(r"^LOAD ([^\n]+\.(?:o|obj))$", text, re.M)))
        for raw in standalone:
            path = Path(raw)
            if not path.is_absolute():
                path = build / path
            path = path.resolve()
            name = self.normalized(path)
            if path.is_relative_to(build):
                relative = path.relative_to(build).as_posix()
                if relative not in output_mapping:
                    self.missing.append("unresolved standalone object: " + name)
                    continue
                source, output = output_mapping[relative]
                collect_object(relative, source, output)
                self.objects.append({"path": name, "image": image, "source": self.normalized(source)})
            else:
                self.add(path)
                self.objects.append({"path": name, "image": image})

    def collect_certificates(self, config: str):
        """Only the reviewed custom-only profile may reference a project PEM."""
        def enabled(name):
            return bool(re.search(r"^#define " + re.escape(name) + r"\s+1$", config, re.M))

        bundle = enabled("CONFIG_MBEDTLS_CERTIFICATE_BUNDLE")
        custom = enabled("CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE")
        full = enabled("CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL")
        common = enabled("CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_CMN")
        deprecated = enabled("CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEPRECATED_LIST")
        ca = self.sdk / "components/mbedtls/esp_crt_bundle"
        if bundle:
            self.add(ca / "gen_crt_bundle.py")
            if full or common:
                self.add(ca / "cacrt_all.pem")
                self.add(ca / "cacrt_local.pem")
            if common:
                self.add(ca / "cmn_crt_authorities.csv")
            if deprecated:
                self.add(ca / "cacrt_deprecated.pem")
        if not custom:
            return
        paths = re.findall(r"^#define CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE_PATH\s+([^\n]+)$", config, re.M)
        if (not bundle or full or common or deprecated or
                not enabled("CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_NONE") or
                paths != ['"' + CUSTOM_CA_CONFIG_PATH + '"'] or
                Path(self.description.get("project_path", "")).resolve() != (PROJECT / "firmware").resolve()):
            self.missing.append("custom certificate source/profile requires separate license review")
            return
        source = PROJECT / CUSTOM_CA_SOURCE
        # Even a symlink to an approved-root file changes the source identity.
        if source.resolve() != source.absolute():
            self.missing.append("custom certificate source must be the reviewed regular file")
            return
        payload = self.build / "esp-idf/mbedtls/x509_crt_bundle"
        assembly = self.build / "x509_crt_bundle.S"
        names = [self.add(path) for path in (source, ca / "gen_crt_bundle.py", payload, assembly)]
        if any(name not in self.paths for name in names):
            return
        expected = certificate_bundle_bytes(source.read_bytes())
        observed = payload.read_bytes()
        embedded = embedded_certificate_bytes(assembly.read_text())
        if expected != observed or observed != embedded:
            self.missing.append("generated certificate bundle differs from reviewed custom PEM")
        self.ca_bundles.append({
            "profile": "forearm-roots-custom-only",
            "source": {"path": names[0], "sha256": self.digest(names[0])},
            "generator": {"path": names[1], "sha256": self.digest(names[1])},
            "payload": {"path": names[2], "sha256": self.digest(names[2])},
            "embedded_source": {"path": names[3], "sha256": self.digest(names[3])},
            "expected_payload_sha256": hashlib.sha256(expected).hexdigest(),
            "certificate_count": struct.unpack_from(">H", expected)[0],
            "verified": expected == observed == embedded,
        })

    def collect(self):
        version = self.description.get("git_revision", "").lstrip("v")
        if version != "5.3.6":
            self.missing.append("SDK version has no reviewed inventory: " + version)
        self.collect_build(self.build, "application", self.description["project_name"] + ".map")
        self.collect_build(self.build / "bootloader", "bootloader", "bootloader.map")
        # Embedded CA data has no C copyright header, so explicitly inventory
        # both the generated payload and every public source input.
        self.stage = "certificate source evidence"
        config = (self.build / "config/sdkconfig.h").read_text()
        self.collect_certificates(config)
        return self


def audit(inputs: Inputs, catalog: dict) -> dict:
    missing = list(inputs.missing)
    if catalog.get("review_status") != "approved":
        missing.append("license coverage catalog has not been approved after review")
    approved = catalog["inputs"]
    license_files = set()
    input_differences = []
    reviewed_variants_used = []
    for name in sorted(inputs.paths):
        record = approved.get(name)
        observed = inputs.digest(name)
        if record is None:
            missing.append("unreviewed input: " + name)
            input_differences.append({"path": name, "expected_sha256": None,
                                      "observed_sha256": observed})
            continue
        variant = next((variant for variant in record.get("reviewed_variants", [])
                        if variant["sha256"] == observed), None)
        variant_approved = variant is not None and catalog.get("variant_provenance", {}).get(
            variant.get("provenance"), {}).get("review_status") == "approved"
        if record["sha256"] != observed and not variant_approved:
            missing.append("reviewed input changed: " + name)
            input_differences.append({"path": name, "expected_sha256": record["sha256"],
                                      "observed_sha256": observed})
        elif record["sha256"] != observed:
            reviewed_variants_used.append({"path": name, "sha256": observed,
                                           "provenance": variant["provenance"]})
        license_files.update(record["license_files"])
    for record in catalog["license_files"]:
        path = PROJECT / record["path"]
        if not path.is_file() or sha256(path) != record["sha256"]:
            missing.append("license evidence missing/changed: " + record["path"])
    license_files.update(record["path"] for record in catalog["license_files"])
    if CUSTOM_CA_INPUT in inputs.paths:
        evidence = {record["path"]: record for record in catalog["license_files"]}
        for name in (CUSTOM_CA_SOURCE, "LICENSES/firmware-5.3.6/MPL-2.0.txt"):
            if name not in evidence:
                missing.append("custom certificate license evidence missing: " + name)
            license_files.add(name)
    application = inputs.build / inputs.description["app_bin"]
    bootloader = inputs.build / "bootloader/bootloader.bin"
    for path in (application, bootloader):
        if not path.is_file():
            missing.append("built image missing: " + inputs.normalized(path))
    for archive in inputs.archives.values():
        for image in archive["images"]:
            binary = application if image == "application" else bootloader
            # A partially rebuilt tree is not evidence for the existing image.
            relative = archive["path"]
            roots = {"sdk": inputs.sdk, "toolchain": inputs.toolchain, "build": inputs.build, "project": PROJECT}
            prefix, _, suffix = relative.partition("/")
            archive_path = roots[prefix] / suffix
            if binary.is_file() and archive_path.stat().st_mtime_ns > binary.stat().st_mtime_ns:
                missing.append("image predates linked archive: " + relative)
    report = {
        "schema_version": 1,
        "complete": not missing,
        "application_sha256": sha256(application) if application.is_file() else "",
        "bootloader_sha256": sha256(bootloader) if bootloader.is_file() else "",
        "sdk_version": inputs.description.get("git_revision", "").lstrip("v"),
        "coverage_catalog_sha256": sha256(CATALOG),
        "archives": sorted(inputs.archives.values(), key=lambda record: record["path"]),
        "standalone_objects": inputs.objects,
        "reviewed_input_count": len(inputs.paths),
        "input_differences": input_differences,
        "reviewed_variants_used": reviewed_variants_used,
        "ca_sources": [{"path": name, "sha256": inputs.digest(name)} for name in sorted(inputs.paths)
                       if name.endswith(("/cacrt_all.pem", "/cacrt_local.pem", "/cacrt_deprecated.pem", "/forearm-roots.pem"))],
        "ca_bundles": getattr(inputs, "ca_bundles", []),
        "license_files": sorted(license_files),
        "missing": sorted(set(missing)),
    }
    return report


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--sdk-path", type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    inputs = None
    stage = "build description"
    try:
        inputs = Inputs(args.build_dir, args.sdk_path)
        inputs.collect()
        stage = "reviewed catalog comparison"
        inputs.stage = stage
        report = audit(inputs, json.loads(CATALOG.read_text()))
    except (AuditError, OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        # Never publish machine-specific exception paths in the release report.
        stage = inputs.stage if inputs is not None else stage
        # Stage names and our own AuditError messages contain only fixed text;
        # never serialize arbitrary OS/JSON/subprocess exception paths.
        diagnostic = {"stage": stage, "error_type": type(error).__name__}
        if isinstance(error, AuditError):
            diagnostic["detail"] = str(error)
        report = {"schema_version": 1, "complete": False, "application_sha256": "", "bootloader_sha256": "",
                  "sdk_version": "", "archives": [], "license_files": [],
                  "diagnostic": diagnostic,
                  "missing": ["audit inputs could not be resolved; check final build, Ninja, SDK and reviewed catalog"]}
        print("Firmware license audit could not resolve its inputs:", type(error).__name__, "at", stage)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + "\n")
    print("Firmware license audit:", "complete" if report["complete"] else "INCOMPLETE",
          "(%d missing checks)" % len(report["missing"]))
    return 0 if report["complete"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
