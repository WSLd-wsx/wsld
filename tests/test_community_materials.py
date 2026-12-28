from pathlib import Path
import runpy
import unittest

checks = runpy.run_path(str(Path(__file__).resolve().parents[1] /
                            'scripts/assemble-community-materials.py'))['adapter_checks']


class CommunityAdapterTests(unittest.TestCase):
    def test_all_delivered_files_are_bound_to_runtime_bytes(self):
        product = {f'guest-adapters/{mode}/{name}' for mode in ('hyprland', 'plasma')
                   for name in ('manifest.json', 'wsx-guest')}
        for optional in (set(), {'guest-adapters/mutter/manifest.json', 'guest-adapters/mutter/session.py'},
                         {'guest-adapters/xfce/manifest.json', 'guest-adapters/xfce/wsx-guest'},
                         {'guest-adapters/cosmic/manifest.json', 'guest-adapters/cosmic/wsx-guest'}):
            product.update(optional)
            mapping = {name: 'runtime/' + name for name in product}
            self.assertEqual(checks(product, set(mapping.values())), mapping)
        missing = 'guest-adapters/cosmic/wsx-guest'
        runtime = set(mapping.values())
        with self.assertRaises(ValueError):
            checks(product - {missing}, runtime)
        with self.assertRaises(ValueError):
            checks(product - {missing}, runtime - {mapping[missing]})
        for extra in ('guest-adapters/cosmic/other', 'guest-adapters/unknown/wsx-guest'):
            with self.assertRaises(ValueError):
                checks(product | {extra}, runtime | {'runtime/' + extra})
