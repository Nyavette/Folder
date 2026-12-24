"""全新 demo 沒有快取時的建索引耗時。"""
from pathlib import Path
import unittest

from main import demo


class IndexCrawl(unittest.TestCase):
    def test_cold_index_crawl(self):
        with demo(cold=True) as (_, env, lines):
            self.assertFalse(any(s.startswith("index loaded\t") for s in lines))
            records = [s for s in lines if s.startswith("crawl\t")]
            self.assertEqual(len(records), 1)
            self.assertRegex(records[0], r"^crawl\t[1-9]\d* folders\t\d+ files\t\d+ ms$")
            self.assertGreater(Path(env["FOLDER_FM_DEMO_DIR"], "fm-index.bin").stat().st_size, 0)
            print(records[0], flush=True)
