import datetime as dt
from pathlib import Path
import sqlite3
import tempfile
import unittest
from reconcile_usage import compare, receipts


class Reconciliation(unittest.TestCase):
    def test_scope_and_unknowns(self):
        db = sqlite3.connect(':memory:')
        self.addCleanup(db.close)
        db.executescript("""
        CREATE TABLE teacher_ai_charges(id,teacher_id,day,released);
        CREATE TABLE ai_quota_debits(charge_id,job_id,input_tokens,output_tokens,unit_price);
        INSERT INTO teacher_ai_charges VALUES(1,2,1,0),(2,2,1,0),(3,2,1,1),(4,4,1,0),(5,2,0,0);
        INSERT INTO ai_quota_debits VALUES(1,'job-1',10,5,2),(2,NULL,NULL,NULL,2),
            (3,'released',1,1,2),(4,'private',1,1,2),(5,'old',1,1,2);
        """)
        for receipt, state in [((10,5,30),'一致'),((11,5,30),'用量差异'),((10,5,40),'参考价差异')]:
            rows = list(compare(db, 2, dt.date(1970,1,2), {'job-1':receipt,'unknown':(1,1,1)}))
            self.assertEqual([r[-1] for r in rows], [state,'本地待核对','无本地有效扣次'])
            self.assertIsNone(rows[1][4])

    def test_input(self):
        with tempfile.TemporaryDirectory() as td:
            f = Path(td) / 'receipts.csv'
            for bad in ['=formula,1,1,1', 'job-1,1,1,1', 'ok,1,-1,1']:
                f.write_text('job_id,input_tokens,output_tokens,charged_micro_cny\njob-1,1,1,1\n'+bad, encoding='utf8')
                with self.assertRaises(ValueError):
                    receipts(f)


if __name__ == '__main__':
    unittest.main()
