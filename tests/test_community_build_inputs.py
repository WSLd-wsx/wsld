import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
import zipfile

SCRIPT = Path(__file__).resolve().parents[1] / 'scripts/community-build-inputs.py'
SPEC = importlib.util.spec_from_file_location('community_build_inputs', SCRIPT)
INPUTS = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(INPUTS)


class CommunityBuildInputsTests(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        self.args = SimpleNamespace(host_tag='host-fixture', kernel_tag='wsx-kernel-1-1')
        for name in ('source', 'evidence', 'kernel_modules', 'service'):
            directory = root / name
            directory.mkdir()
            setattr(self.args, name, directory)
        self.args.runtime = root / 'runtime.zip'
        self.args.runtime.write_bytes(b'host')
        self.args.package = root / 'product.zip'
        self.git('init', '-q')
        (self.args.source / 'community').mkdir()
        (self.args.source / 'community/Cargo.lock').write_bytes(b'lock\n')
        (self.args.source / 'guest.py').write_bytes(b'print(1)\n')
        self.git('add', '.')
        self.git('-c', 'user.name=Fixture', '-c', 'user.email=test@example.invalid',
                 'commit', '-qm', 'Fixture')
        self.write_json(self.args.evidence / 'community-build-toolchain.json', {
            'source': self.git('rev-parse', 'HEAD'), 'version': '0.2.11',
            'rustc': '1.95.0', 'cargo': '1.95.0', 'msvc': '14.44.35207',
            'msvc_compiler_sha256': 'a' * 64, 'msvc_linker_sha256': 'b' * 64,
            'windows_sdk': '10.0.26100.0', 'windows_platform': 'X64-20348',
        })
        archive = 'modules_6.18.tar.gz'
        (self.args.kernel_modules / archive).write_bytes(b'kernel')
        self.write_json(self.args.kernel_modules / 'index.json', {'modules': [{
            'archive': archive, 'sha256': hashlib.sha256(b'kernel').hexdigest(),
        }]})
        for directory, name in (
            (self.args.service, 'wsx-service-build-platform.tsv'),
            (self.args.service, 'wsx-service-packages.tsv'),
        ):
            (directory / name).write_bytes(b'fixture 1.0\n')
        self.package('wsxdesk.exe', b'local')

    def git(self, *args):
        return subprocess.check_output(['git', '-C', str(self.args.source), *args], text=True).strip()

    @staticmethod
    def write_json(path, content):
        path.write_text(json.dumps(content), encoding='utf-8')

    def package(self, filename, content):
        with zipfile.ZipFile(self.args.package, 'w') as package:
            package.writestr(filename, content)

    def test_compares_input_and_layout_without_requiring_identical_zip_bytes(self):
        before = INPUTS.capture(self.args)
        self.package('wsxdesk.exe', b'remote output')
        self.assertEqual(before, INPUTS.capture(self.args))
        self.package('unexpected.exe', b'remote output')
        self.assertNotEqual(before['package_layout_sha256'],
                            INPUTS.capture(self.args)['package_layout_sha256'])

    def test_detects_dependency_and_build_platform_changes(self):
        before = INPUTS.capture(self.args)
        (self.args.service / 'wsx-service-build-platform.tsv').write_bytes(b'fixture 2.0\n')
        (self.args.service / 'wsx-service-packages.tsv').write_bytes(b'fixture 2.0\n')
        after = INPUTS.capture(self.args)
        self.assertNotEqual(before['service_build_platform_sha256'], after['service_build_platform_sha256'])
        self.assertNotEqual(before['service_packages_sha256'], after['service_packages_sha256'])

    def test_rejects_bundled_venus_even_without_manifest(self):
        spec = importlib.util.spec_from_file_location('community_audit', SCRIPT.with_name('audit-community-package.py'))
        audit = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(audit)
        for member in ('guest-graphics/venus-linux-x64/virtio_icd.json', 'other/LIBVULKAN_VIRTIO.SO'):
            self.package(member, b'fixture')
            with self.assertRaisesRegex(ValueError, 'system Venus'):
                audit.audit(self.args.package, self.args.evidence / 'audit.json')

    def test_accepts_different_windows_versions_but_rejects_a_different_toolchain(self):
        local = INPUTS.capture(self.args)
        local['tested_zip_sha256'] = 'a' * 64
        remote = INPUTS.capture(self.args)
        remote['toolchain']['windows_platform'] = 'X64-26100'
        INPUTS.verify(remote, local)
        remote['toolchain']['windows_sdk'] = '10.0.22621.0'
        with self.assertRaisesRegex(ValueError, 'inputs differ: toolchain'):
            INPUTS.verify(remote, local)

    def test_rejects_crlf_source(self):
        (self.args.source / 'guest.py').write_bytes(b'print(1)\r\n')
        with self.assertRaisesRegex(ValueError, 'Cross-platform source must use LF'):
            INPUTS.capture(self.args)


if __name__ == '__main__':
    unittest.main()
