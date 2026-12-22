import hashlib
import importlib.util
import io
import json
from pathlib import Path
import tarfile
import tempfile
import unittest

spec = importlib.util.spec_from_file_location('stage_kernel_assets', Path(__file__).resolve().parents[1] / 'scripts/stage-kernel-assets.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class StageKernelAssetsTests(unittest.TestCase):
    def test_accepts_packaged_release_candidate_version(self):
        self.assertIsNotNone(module.VERSION.fullmatch('6.18.60.0-rc2-1'))

    def test_rejects_invalid_kernel_version_before_staging(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / 'source'
            source.mkdir()
            (source / 'modules_not-a-version.tar.gz').write_bytes(b'fixture')
            with self.assertRaisesRegex(ValueError, 'Invalid kernel version'):
                module.stage(source, root / 'result')
            self.assertFalse((root / 'result').exists())

    def test_stages_only_exact_stable_wsl_versions_from_release_or_index(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / 'source'
            source.mkdir()
            for version in ('6.18.58.1-1', '6.18.58.1-2', '6.18.64.1-1'):
                archive = source / f'modules_{version}.tar.gz'
                with tarfile.open(archive, 'w:gz', format=tarfile.USTAR_FORMAT) as out:
                    out.addfile(tarfile.TarInfo('virtio-gpu.ko'))
                metadata = {
                    'schema_version': 1, 'kernel_version': version, 'archive': archive.name,
                    'archive_bytes': archive.stat().st_size,
                    'archive_sha256': hashlib.sha256(archive.read_bytes()).hexdigest(),
                }
                (source / f'modules_{version}-22-1.json').write_text(json.dumps(metadata))

            allowed = {'6.18.58.1-1'}
            module.stage(source, root / 'community', allowed)
            module.stage(source, root / 'runtime')
            module.stage_verified_index(root / 'runtime', root / 'store', allowed)
            for edition in ('community', 'store'):
                staged = root / edition
                index = json.loads((staged / 'index.json').read_bytes())
                self.assertEqual([entry['kernel_version'] for entry in index['modules']], ['6.18.58.1-1'])
                self.assertEqual({path.name for path in staged.iterdir()}, {'index.json', 'modules_6.18.58.1-1.tar.gz'})
            with self.assertRaisesRegex(ValueError, 'No eligible module archives'):
                module.stage(source, root / 'empty', set())
            self.assertFalse((root / 'empty').exists())

    def test_stages_verified_archive_and_rejects_mutation(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / 'source'
            source.mkdir()
            archive = source / 'modules_6.18.58.1-1.tar.gz'
            payload = b'verified fixture'
            member = tarfile.TarInfo('virtio-gpu.ko')
            member.size = len(payload)
            with tarfile.open(archive, 'w:gz', format=tarfile.USTAR_FORMAT) as out:
                out.addfile(member, io.BytesIO(payload))
            metadata = {'schema_version': 1, 'kernel_version': '6.18.58.1-1', 'archive': archive.name,
                        'archive_bytes': archive.stat().st_size, 'archive_sha256': hashlib.sha256(archive.read_bytes()).hexdigest()}
            (source / 'modules_6.18.58.1-1-22-1.json').write_text(json.dumps(metadata))
            module.stage(source, root / 'result')
            with self.assertRaisesRegex(ValueError, 'Missing modules.*6.18.54.1-1'):
                module.stage(source, root / 'incomplete', {'6.18.54.1-1', '6.18.58.1-1'},
                             require_coverage=True)
            self.assertFalse((root / 'incomplete').exists())
            index = json.loads((root / 'result/index.json').read_bytes())
            self.assertEqual(index['modules'][0]['sha256'], metadata['archive_sha256'])
            archive.write_bytes(b'modified fixture')
            with self.assertRaisesRegex(ValueError, 'metadata mismatch'):
                module.stage(source, root / 'rejected')
            self.assertFalse((root / 'rejected').exists())
            member.mtime = 1795161600.25
            with tarfile.open(archive, 'w:gz', format=tarfile.PAX_FORMAT) as out:
                out.addfile(member, io.BytesIO(payload))
            metadata.update(archive_bytes=archive.stat().st_size,
                            archive_sha256=hashlib.sha256(archive.read_bytes()).hexdigest())
            (source / 'modules_6.18.58.1-1-22-1.json').write_text(json.dumps(metadata))
            with self.assertRaisesRegex(ValueError, 'Unsupported runtime module tar header'):
                module.stage(source, root / 'pax-rejected')
            self.assertFalse((root / 'pax-rejected').exists())


if __name__ == '__main__':
    unittest.main()
