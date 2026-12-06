import importlib.util
from pathlib import Path
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / 'core' / 'guest' / 'browser-interop.py'
SPEC = importlib.util.spec_from_file_location('browser_interop', SCRIPT)
INTEROP = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(INTEROP)


class BrowserInteropTests(unittest.TestCase):
    def test_combines_features_and_preserves_other_flags(self):
        self.assertEqual(INTEROP.browser_options([
            '--ozone-platform=wayland', '--enable-features=OverlayScrollbar',
            '--use-webgpu-adapter=opengles', '--force-webgpu-compat',
            '--enable-features=OverlayScrollbar,TouchpadOverscrollHistoryNavigation',
        ]), [
            '--ozone-platform=wayland',
            '--enable-features=OverlayScrollbar,TouchpadOverscrollHistoryNavigation,ForceEnableWebGpuInterop',
        ])

    def test_preserves_explicit_interop_disable(self):
        self.assertIsNone(INTEROP.browser_options([
            '--disable-features=SomeFeature,ForceEnableWebGpuInterop',
        ]))


if __name__ == '__main__':
    unittest.main()
