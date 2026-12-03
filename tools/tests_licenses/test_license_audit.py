"""Safety properties of release-license gating; no SDK or hardware required."""
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from unittest.mock import patch

MODULE_PATH = Path(__file__).resolve().parents[1] / "audit_firmware_licenses.py"
SPEC = importlib.util.spec_from_file_location("firmware_license_audit", MODULE_PATH)
audit = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(audit)
REVIEW_SPEC = importlib.util.spec_from_file_location("firmware_license_review", MODULE_PATH.with_name("review_firmware_license_inputs.py"))
review = importlib.util.module_from_spec(REVIEW_SPEC)
with patch.dict(sys.modules, {"audit_firmware_licenses": audit}):
    REVIEW_SPEC.loader.exec_module(review)


class LicenseAuditTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name).resolve()
        self.build = self.root / "build"
        (self.build / "bootloader").mkdir(parents=True)
        (self.build / "app.bin").write_bytes(b"application image")
        (self.build / "bootloader/bootloader.bin").write_bytes(b"bootloader image")
        (self.root / "LICENSES").mkdir()
        (self.root / "LICENSES/example.txt").write_text("Reviewed full license")
        source = self.root / "reviewed.h"
        source.write_text("Reviewed source/header")
        self.inputs = audit.Inputs.__new__(audit.Inputs)
        self.inputs.build = self.build
        self.inputs.sdk = self.root / "sdk"
        self.inputs.toolchain = self.root / "toolchain"
        self.inputs.description = {"app_bin": "app.bin", "git_revision": "v5.3.6"}
        self.inputs.paths = {"sdk/reviewed.h": source}
        self.inputs.missing = []
        self.inputs.archives = {}
        self.inputs.objects = []
        self.inputs.ca_bundles = []
        self.catalog = {"review_status": "approved", "inputs": {"sdk/reviewed.h": {
            "sha256": audit.sha256(source), "license_files": ["LICENSES/example.txt"]}},
            "license_files": [{"path": "LICENSES/example.txt", "sha256": audit.sha256(self.root / "LICENSES/example.txt")}]}
        (self.root / "coverage.json").write_text(json.dumps(self.catalog))
        p1 = patch.object(audit, "PROJECT", self.root)
        p2 = patch.object(audit, "CATALOG", self.root / "coverage.json")
        p1.start(); p2.start()
        self.addCleanup(p1.stop); self.addCleanup(p2.stop)

    def test_complete_binds_both_exact_images(self):
        report = audit.audit(self.inputs, self.catalog)
        self.assertTrue(report["complete"])
        self.assertEqual(report["missing"], [])
        self.assertEqual(report["input_differences"], [])
        self.assertEqual(report["application_sha256"], hashlib.sha256(b"application image").hexdigest())
        self.assertEqual(report["bootloader_sha256"], hashlib.sha256(b"bootloader image").hexdigest())
        self.assertNotIn(str(self.root), json.dumps(report))

    def test_changed_header_cannot_inherit_approval(self):
        self.inputs.paths["sdk/reviewed.h"].write_text("Modified upstream code")
        report = audit.audit(self.inputs, self.catalog)
        self.assertFalse(report["complete"])
        self.assertIn("reviewed input changed: sdk/reviewed.h", report["missing"])
        self.assertEqual(report["input_differences"], [{
            "path": "sdk/reviewed.h",
            "expected_sha256": self.catalog["inputs"]["sdk/reviewed.h"]["sha256"],
            "observed_sha256": audit.sha256(self.inputs.paths["sdk/reviewed.h"])}])
        self.assertNotIn(str(self.root), json.dumps(report))

    def test_unrecognized_member_source_fails_closed(self):
        new = self.root / "new-source.c"
        new.write_text("New source absent from the reviewed catalog")
        self.inputs.paths["sdk/new-source.c"] = new
        report = audit.audit(self.inputs, self.catalog)
        self.assertFalse(report["complete"])
        self.assertIn("unreviewed input: sdk/new-source.c", report["missing"])
        self.assertEqual(report["input_differences"], [{
            "path": "sdk/new-source.c", "expected_sha256": None,
            "observed_sha256": audit.sha256(new)}])

    def test_reviewed_platform_variant_is_exact_and_retains_original(self):
        record = self.catalog["inputs"]["sdk/reviewed.h"]
        original = self.inputs.paths["sdk/reviewed.h"].read_bytes()
        alternate = b"Reviewed platform configuration with identical license"
        alternate_hash = hashlib.sha256(alternate).hexdigest()
        record["reviewed_variants"] = [{"sha256": alternate_hash, "provenance": "official-linux-package"}]
        self.catalog["variant_provenance"] = {"official-linux-package": {"review_status": "approved"}}
        self.assertTrue(audit.audit(self.inputs, self.catalog)["complete"])
        self.inputs.paths["sdk/reviewed.h"].write_bytes(alternate)
        report = audit.audit(self.inputs, self.catalog)
        self.assertTrue(report["complete"])
        self.assertEqual(report["reviewed_variants_used"], [{
            "path": "sdk/reviewed.h", "sha256": alternate_hash, "provenance": "official-linux-package"}])
        self.inputs.paths["sdk/reviewed.h"].write_bytes(alternate + b" unreviewed edit")
        self.assertFalse(audit.audit(self.inputs, self.catalog)["complete"])
        self.inputs.paths["sdk/reviewed.h"].write_bytes(original)
        self.assertTrue(audit.audit(self.inputs, self.catalog)["complete"])

    def test_variant_does_not_approve_another_path_or_unreviewed_provenance(self):
        record = self.catalog["inputs"]["sdk/reviewed.h"]
        alternate = b"Exact reviewed alternate"
        self.inputs.paths["sdk/reviewed.h"].write_bytes(alternate)
        variant = {"sha256": hashlib.sha256(alternate).hexdigest(), "provenance": "official-linux-package"}
        record["reviewed_variants"] = [variant]
        self.assertFalse(audit.audit(self.inputs, self.catalog)["complete"])
        self.catalog["variant_provenance"] = {"official-linux-package": {"review_status": "candidate"}}
        self.assertFalse(audit.audit(self.inputs, self.catalog)["complete"])
        self.catalog["variant_provenance"]["official-linux-package"]["review_status"] = "approved"
        other = self.root / "other.h"
        other.write_bytes(alternate)
        self.inputs.paths["sdk/other.h"] = other
        self.catalog["inputs"]["sdk/other.h"] = {
            "sha256": hashlib.sha256(b"Original other file").hexdigest(),
            "license_files": record["license_files"]}
        report = audit.audit(self.inputs, self.catalog)
        self.assertFalse(report["complete"])
        self.assertEqual(report["input_differences"][0]["path"], "sdk/other.h")

    def test_missing_or_changed_license_fails_closed(self):
        (self.root / "LICENSES/example.txt").unlink()
        self.assertFalse(audit.audit(self.inputs, self.catalog)["complete"])

    def test_candidate_or_stale_build_never_approves(self):
        self.catalog["review_status"] = "candidate"
        self.assertFalse(audit.audit(self.inputs, self.catalog)["complete"])
        self.catalog["review_status"] = "approved"
        self.inputs.missing.append("unbuilt source/header: sdk/reviewed.h")
        self.assertFalse(audit.audit(self.inputs, self.catalog)["complete"])

    def test_private_local_paths_are_rejected_without_reading(self):
        self.inputs.sdk = self.root / ".local/sdk"
        self.inputs.build = self.root / ".local/build"
        with self.assertRaises(audit.AuditError):
            self.inputs.normalized(self.root / ".local/private/credentials.json")
        self.assertEqual(self.inputs.normalized(self.root / ".local/sdk/include/public.h"), "sdk/include/public.h")

    def test_compile_database_paths_use_entry_directory(self):
        directory = self.build / "work"
        directory.mkdir()
        source, output = audit.compile_paths({
            "directory": str(directory), "file": "../../sdk/source.c",
            "output": "../objects/source.c.obj"}, self.build)
        self.assertEqual(source, self.root / "sdk/source.c")
        self.assertEqual(output, self.build / "objects/source.c.obj")
        with self.assertRaises(audit.AuditError):
            audit.compile_paths({"directory": str(directory), "file": "source.c",
                                 "output": "../../outside.obj"}, self.build)

    def test_real_collection_accepts_absolute_relative_and_optional_output(self):
        """Exercise map/dependency resolution with CMake's portable DB variants."""
        sdk = self.root / "sdk"
        sdk.mkdir()
        source = sdk / "source.c"
        source.write_text("/* Reviewed source */\n")
        object_relative = "esp-idf/example/CMakeFiles/__idf_example.dir/source.c.obj"
        output = self.build / object_relative
        output.parent.mkdir(parents=True)
        output.write_bytes(b"compiled object")
        archive = self.build / "esp-idf/example/libexample.a"
        archive.write_bytes(b"built archive")
        (self.build / "app.map").write_text(
            "Archive member included to satisfy reference by file (symbol)\n\n"
            "esp-idf/example/libexample.a(source.c.obj)\n"
            "Discarded input sections\n")
        dependency_output = object_relative + ": #deps 1, deps mtime 1 (VALID)\n    " + str(source) + "\n\n"
        variants = [
            {"output": str(output)},
            {"output": object_relative},
            {"arguments": ["cc", "-c", str(source), "-o", object_relative]},
            {"command": "cc -c ../sdk/source.c -o '" + object_relative + "'"},
            {"arguments": ["cc", "-c", str(source), "-o" + object_relative]},
        ]
        for variant in variants:
            with self.subTest(variant=variant):
                command = {"directory": str(self.build), "file": "../sdk/source.c", **variant}
                (self.build / "compile_commands.json").write_text(json.dumps([command]))
                self.inputs.paths = {}
                self.inputs.archives = {}
                self.inputs.missing = []
                with patch.object(audit.subprocess, "run", return_value=subprocess.CompletedProcess(
                        ["ninja", "-t", "deps"], 0, dependency_output, "")):
                    self.inputs.collect_build(self.build, "application", "app.map")
                self.assertEqual(self.inputs.missing, [])
                self.assertEqual(set(self.inputs.paths), {"sdk/source.c"})
                member = self.inputs.archives["build/esp-idf/example/libexample.a"]["members"][0]
                self.assertEqual(member, {"name": "source.c.obj", "sources": ["sdk/source.c"]})

    def test_missing_or_ambiguous_compile_output_fails_closed(self):
        base = {"directory": str(self.build), "file": "source.c"}
        for arguments in (["cc", "-c", "source.c"], ["cc", "-o"],
                          ["cc", "-o", "one.obj", "-o", "two.obj"]):
            with self.subTest(arguments=arguments), self.assertRaises(audit.AuditError):
                audit.compile_paths({**base, "arguments": arguments}, self.build)

    def test_resolution_failure_reports_stage_without_exception_paths(self):
        (self.build / "project_description.json").write_text(json.dumps({
            "idf_path": str(self.inputs.sdk),
            "c_compiler": str(self.inputs.toolchain / "bin/cc")}))
        report_path = self.build / "license-audit.json"

        def fail_collect(inputs):
            inputs.stage = "application compile database"
            raise ValueError("unpublished personal path: " + str(self.root))

        with patch.object(audit.Inputs, "collect", fail_collect), \
                patch.object(sys, "argv", ["audit", "--build-dir", str(self.build),
                                            "--output", str(report_path)]), redirect_stdout(io.StringIO()):
            self.assertEqual(audit.main(), 1)
        report = json.loads(report_path.read_text())
        self.assertFalse(report["complete"])
        self.assertEqual(report["diagnostic"], {
            "stage": "application compile database", "error_type": "ValueError"})
        self.assertNotIn(str(self.root), report_path.read_text())

    def custom_ca_fixture(self):
        self.inputs.description["project_path"] = str(self.root / "firmware")
        source = self.root / audit.CUSTOM_CA_SOURCE
        source.parent.mkdir(parents=True)
        source.write_bytes(b"Exact reviewed synthetic public PEM input")
        generator = self.inputs.sdk / "components/mbedtls/esp_crt_bundle/gen_crt_bundle.py"
        generator.parent.mkdir(parents=True)
        generator.write_text("# Reviewed synthetic certificate generator\n")
        payload = self.build / "esp-idf/mbedtls/x509_crt_bundle"
        payload.parent.mkdir(parents=True)
        expected = b"\x00\x01exact generated subject and key"
        payload.write_bytes(expected)
        assembly = self.build / "x509_crt_bundle.S"
        assembly.write_text("_binary_x509_crt_bundle_start: /* for objcopy compatibility */\n.byte " +
                            ", ".join(f"0x{x:02x}" for x in expected) +
                            "\n\n.global _binary_x509_crt_bundle_end\n_binary_x509_crt_bundle_end:\n"
                            "x509_crt_bundle_length:\n.long " + str(len(expected)) + "\n")
        config = ("#define CONFIG_MBEDTLS_CERTIFICATE_BUNDLE 1\n"
                  "#define CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE 1\n"
                  "#define CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_NONE 1\n"
                  '#define CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE_PATH "' + audit.CUSTOM_CA_CONFIG_PATH + '"\n')
        return source, payload, assembly, expected, config

    def test_reviewed_custom_only_profile_binds_source_generator_and_payload(self):
        source, payload, assembly, expected, config = self.custom_ca_fixture()
        with patch.object(audit, "certificate_bundle_bytes", return_value=expected) as derive:
            self.inputs.collect_certificates(config)
        derive.assert_called_once_with(source.read_bytes())
        self.assertEqual(self.inputs.missing, [])
        self.assertIn(audit.CUSTOM_CA_INPUT, self.inputs.paths)
        self.assertNotIn("sdk/components/mbedtls/esp_crt_bundle/cacrt_all.pem", self.inputs.paths)
        record = self.inputs.ca_bundles[0]
        self.assertTrue(record["verified"])
        self.assertEqual(record["payload"]["sha256"], audit.sha256(payload))
        self.assertEqual(record["source"]["sha256"], audit.sha256(source))
        self.assertEqual(record["certificate_count"], 1)
        self.assertEqual(record["embedded_source"]["path"], "build/x509_crt_bundle.S")
        self.assertNotIn(str(self.root), json.dumps(record))

    def test_other_custom_paths_or_mixed_profiles_fail_without_reading_them(self):
        _, _, _, expected, config = self.custom_ca_fixture()
        variants = [config.replace(audit.CUSTOM_CA_CONFIG_PATH, "/private/unreviewed.pem"),
                    config.replace(audit.CUSTOM_CA_CONFIG_PATH, "../LICENSES/other.pem"),
                    config.replace("CERTIFICATE_BUNDLE_DEFAULT_NONE 1", "CERTIFICATE_BUNDLE_DEFAULT_NONE 0"),
                    config + "#define CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL 1\n",
                    config + "#define CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_CMN 1\n",
                    config + "#define CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEPRECATED_LIST 1\n",
                    config + '#define CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE_PATH "duplicate.pem"\n']
        for variant in variants:
            with self.subTest(config=variant):
                self.inputs.paths = {}; self.inputs.missing = []; self.inputs.ca_bundles = []
                with patch.object(audit, "certificate_bundle_bytes", return_value=expected) as derive:
                    self.inputs.collect_certificates(variant)
                derive.assert_not_called()
                self.assertIn("custom certificate source/profile requires separate license review", self.inputs.missing)
                self.assertNotIn(audit.CUSTOM_CA_INPUT, self.inputs.paths)

    def test_custom_source_symlinks_and_other_project_roots_fail_closed(self):
        source, _, _, expected, config = self.custom_ca_fixture()
        self.inputs.description["project_path"] = str(self.root / "other-firmware")
        self.inputs.collect_certificates(config)
        self.assertIn("custom certificate source/profile requires separate license review", self.inputs.missing)
        self.inputs.description["project_path"] = str(self.root / "firmware")
        other = self.root / "different.pem"; other.write_bytes(source.read_bytes())
        source.unlink(); source.symlink_to(other)
        self.inputs.missing = []
        with patch.object(audit, "certificate_bundle_bytes", return_value=expected) as derive:
            self.inputs.collect_certificates(config)
        derive.assert_not_called()
        self.assertIn("custom certificate source must be the reviewed regular file", self.inputs.missing)

    def test_custom_bundle_and_embedded_payload_must_equal_exact_source_derivation(self):
        _, payload, assembly, expected, config = self.custom_ca_fixture()
        for change in ("binary", "assembly"):
            with self.subTest(change=change):
                self.inputs.missing = []; self.inputs.ca_bundles = []
                payload.write_bytes(expected if change == "assembly" else expected + b"unreviewed")
                original = assembly.read_text()
                if change == "assembly":
                    assembly.write_text(original.replace("0x65", "0x66", 1))
                with patch.object(audit, "certificate_bundle_bytes", return_value=expected):
                    self.inputs.collect_certificates(config)
                self.assertIn("generated certificate bundle differs from reviewed custom PEM", self.inputs.missing)
                self.assertFalse(self.inputs.ca_bundles[-1]["verified"])
                assembly.write_text(original)

    def test_generated_assembly_rejects_unknown_directives_and_wrong_length(self):
        _, _, assembly, expected, _ = self.custom_ca_fixture()
        self.assertEqual(audit.embedded_certificate_bytes(assembly.read_text()), expected)
        with self.assertRaises(audit.AuditError):
            audit.embedded_certificate_bytes(assembly.read_text().replace(".byte ", ".incbin "))
        with self.assertRaises(audit.AuditError):
            audit.embedded_certificate_bytes(assembly.read_text().replace(".long " + str(len(expected)), ".long 1"))

    def test_custom_pem_license_evidence_is_mpl_and_included_in_release_report(self):
        source, _, _, expected, config = self.custom_ca_fixture()
        with patch.object(audit, "certificate_bundle_bytes", return_value=expected):
            self.inputs.collect_certificates(config)
        for name, path in self.inputs.paths.items():
            self.catalog["inputs"][name] = {"sha256": self.inputs.digest(name), "license_files": ["LICENSES/example.txt"]}
        report = audit.audit(self.inputs, self.catalog)
        self.assertFalse(report["complete"])
        self.assertIn("custom certificate license evidence missing: " + audit.CUSTOM_CA_SOURCE, report["missing"])
        mpl = self.root / "LICENSES/firmware-5.3.6/MPL-2.0.txt"
        mpl.parent.mkdir(parents=True); mpl.write_text("Synthetic MPL evidence")
        for path in (source, mpl):
            self.catalog["license_files"].append({"path": path.relative_to(self.root).as_posix(), "sha256": audit.sha256(path)})
        report = audit.audit(self.inputs, self.catalog)
        self.assertTrue(report["complete"])
        self.assertEqual(report["ca_sources"], [{"path": audit.CUSTOM_CA_INPUT, "sha256": audit.sha256(source)}])
        self.assertIn(audit.CUSTOM_CA_SOURCE, report["license_files"])
        license_name, files, _ = review.classify(audit.CUSTOM_CA_INPUT, source, source.read_text(), True)
        self.assertEqual(license_name, "MPL-2.0")
        self.assertIn(audit.CUSTOM_CA_SOURCE, files)
        for name in (audit.CUSTOM_CA_BUNDLE, "build/x509_crt_bundle.S"):
            _, files, _ = review.classify(name, self.build / "unused", "", True)
            self.assertIn(audit.CUSTOM_CA_SOURCE, files)
            self.assertNotIn(review.SDK + "ca-source/cacrt_local.pem", files)

    def test_real_certificate_format_derivation(self):
        try:
            from cryptography import x509
            from cryptography.hazmat.primitives import hashes, serialization
            from cryptography.hazmat.primitives.asymmetric import ec
        except ImportError:
            self.skipTest("real certificate format check uses the ESP-IDF cryptography dependency")
        from datetime import datetime, timedelta, timezone
        key = ec.generate_private_key(ec.SECP256R1())
        name = x509.Name([x509.NameAttribute(x509.NameOID.COMMON_NAME, "Synthetic release audit CA")])
        certificate = (x509.CertificateBuilder().subject_name(name).issuer_name(name)
                       .public_key(key.public_key()).serial_number(1)
                       .not_valid_before(datetime.now(timezone.utc) - timedelta(days=1))
                       .not_valid_after(datetime.now(timezone.utc) + timedelta(days=1)).sign(key, hashes.SHA256()))
        encoded = audit.certificate_bundle_bytes(certificate.public_bytes(serialization.Encoding.PEM))
        import struct
        count, subject_length, key_length = struct.unpack_from(">HHH", encoded)
        self.assertEqual(count, 1)
        self.assertEqual(encoded[6:6 + subject_length], name.public_bytes())
        self.assertEqual(encoded[6 + subject_length:], key.public_key().public_bytes(
            serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo))
        self.assertEqual(len(encoded), 6 + subject_length + key_length)
        with self.assertRaises(audit.AuditError):
            audit.certificate_bundle_bytes(b"-----BEGIN CERTIFICATE-----\nmissing end")


if __name__ == "__main__":
    unittest.main()
