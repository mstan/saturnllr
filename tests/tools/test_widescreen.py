import copy
import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import title_manifest
import title_widescreen


class WidescreenData(unittest.TestCase):
    def setUp(self):
        self.data = json.loads((ROOT / 'tests/wide_title.json').read_text(encoding='utf-8'))

    def refused(self, change, message):
        data = copy.deepcopy(self.data)
        change(data['widescreen'])
        with tempfile.TemporaryDirectory() as output, self.assertRaisesRegex(ValueError, message):
            title_widescreen.generate(data, Path(output))

    def test_tables(self):
        with tempfile.TemporaryDirectory() as output:
            self.assertEqual(title_widescreen.generate(self.data, Path(output)), ['wide_code'])
            sites = (Path(output) / 'saturn_wide_wide_code.h').read_text(encoding='utf-8')
            scenes = (Path(output) / 'saturn_wide_title.h').read_text(encoding='utf-8')
        self.assertIn('{0x601000eu, 0x4211, SATURN_WIDE_LIMIT_RM, -1, 1, 0, 0, 0, 0}', sites)
        self.assertIn('{0x601001au, 0x6473, SATURN_WIDE_POSITION, 1, 1, 0, 0, 1, 0}', sites)  # The game patches it.
        self.assertIn('{0x601001eu, 0x750c, SATURN_WIDE_ROOM, 0, 100664874, 0, 12, 0, 0}', sites)
        self.assertIn('{0x601002cu, 0x6123, SATURN_WIDE_SLOPE, 0, 32768, 0, 40, 0, 0}', sites)
        self.assertIn('{0x6010020u, 0x4129, SATURN_WIDE_SIGNED, 0, 0, 0, 0, 0, 0}', sites)
        self.assertIn('{0x6010024u, 0x672b, SATURN_WIDE_REACH, 0, 1000, 0, 10, 0, 0}', sites)
        self.assertIn('{"stage", true, true, 0x1040217, 2,', scenes)
        self.assertIn('{"menu", false, false, 0x1f, 1,', scenes)

    def test_plain_switch(self):
        with tempfile.TemporaryDirectory() as output:
            for value in (True, False):
                self.assertEqual(title_widescreen.generate({'widescreen': value}, Path(output)), [])
            self.assertEqual(list(Path(output).iterdir()), [])
        self.assertTrue(title_manifest.on_by_default(self.data['widescreen']))
        self.assertFalse(title_manifest.on_by_default({'default': False}))
        self.assertFalse(title_manifest.on_by_default(False))

    def test_refusals(self):
        self.refused(lambda w: w['sites'][0].update(limit=5), 'limit register')
        self.refused(lambda w: w['sites'][0].update(words=['7001']), 'limit register')
        self.refused(lambda w: w['sites'][3].update(words=['4b00']), 'no widescreen value')
        self.refused(lambda w: w['sites'][0].update(words=[]), 'one expected word')
        self.refused(lambda w: w['sites'].append(w['sites'][0]), 'repeated')
        self.refused(lambda w: w['sites'][0].update(kind='guess'), 'kind')
        self.refused(lambda w: w['sites'][-1]['list'].update(entry=0), '1 to 255')
        self.refused(lambda w: w['anchors'][1].update(keys=['06020001']), 'Two sides')
        self.refused(lambda w: w['scenes'][0].update(sprites='map'), 'only be "edge"')
        self.refused(lambda w: w['scenes'][0].update(line_windows='wide'), 'only be "exact"')
        self.refused(lambda w: w['sites'][5].update(extra=40), 'extra')
        self.refused(lambda w: w['sites'][9]['reach'].update(most=0), 'positive distance')
        self.refused(lambda w: w['scenes'][0]['when'][0].update(values=['100']), 'inside its mask')
        self.refused(lambda w: w.update(scenes=[]), 'at least one')
        self.refused(lambda w: w.update(scene=[]), 'Unknown widescreen field')


if __name__ == '__main__':
    unittest.main()
