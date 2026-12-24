"""bench.ps1 原本在已有索引時量測的啟動載入時間。"""
import unittest

from main import demo


class IndexLoad(unittest.TestCase):
    def test_warm_index_load(self):
        with demo() as (_, _, lines):
            records = [s for s in lines if s.startswith("index loaded\t")]
            self.assertEqual(len(records), 1)
            self.assertRegex(records[0], r"^index loaded\t[1-9]\d* entries\t\d+ ms$")
            print(records[0], flush=True)
