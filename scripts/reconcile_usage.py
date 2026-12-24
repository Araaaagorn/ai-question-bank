#!/usr/bin/env python3
"""Read-only reconciliation for one teacher and Shanghai calendar day, by local job_id."""
import argparse
import csv
import datetime as dt
import os
from pathlib import Path
import re
import sqlite3

FIELDS = ['job_id', 'input_tokens', 'output_tokens', 'charged_micro_cny']
JOB = re.compile(r'[A-Za-z0-9][A-Za-z0-9._:-]{0,127}')


def receipts(path):
    rows = {}
    if not path:
        return rows
    with path.open(encoding='utf-8-sig', newline='') as f:
        reader = csv.DictReader(f)
        if reader.fieldnames != FIELDS:
            raise ValueError('回执列名或顺序不符合要求')
        for i, row in enumerate(reader, 2):
            key = row['job_id']
            if not JOB.fullmatch(key or '') or key in rows or None in row:
                raise ValueError(f'第 {i} 行任务号非法、重复或列数不符')
            for field in FIELDS[1:]:
                if not re.fullmatch('[0-9]{1,15}', row[field] or ''):
                    raise ValueError(f'第 {i} 行 {field} 应为非负整数')
            rows[key] = tuple(int(row[f]) for f in FIELDS[1:])
    return rows


def compare(db, teacher, day, bill):
    query = """SELECT d.charge_id,d.job_id,d.input_tokens,d.output_tokens,d.unit_price
               FROM teacher_ai_charges c JOIN ai_quota_debits d ON d.charge_id=c.id
               WHERE c.teacher_id=? AND c.day=? AND c.released=0 ORDER BY c.id"""
    day_id = (day - dt.date(1970, 1, 1)).days
    pending = bill.copy()
    for cid, job, inp, out, unit in db.execute(query, (teacher, day_id)):
        if job and not JOB.fullmatch(job):
            raise ValueError('库内任务号格式不受支持')
        estimate = (inp + out) * unit if unit and inp is not None and out is not None else None
        external = pending.pop(job, None)
        if not job or inp is None or out is None:
            result = '本地待核对'
        elif not external:
            result = '无对应回执'
        elif external[:2] != (inp, out):
            result = '用量差异'
        elif estimate is None:
            result = '用量相同，无参考价'
        elif external[2] != estimate:
            result = '参考价差异'
        else:
            result = '一致'
        yield [cid, job, inp, out, estimate, *(external or ('', '', '')), result]
    for job, receipt in pending.items():
        yield ['', job, '', '', '', *receipt, '无本地有效扣次']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--db', type=Path, required=True)
    parser.add_argument('--teacher', type=int, required=True)
    parser.add_argument('--day', type=dt.date.fromisoformat, required=True)
    parser.add_argument('--receipts', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if not 0 < args.teacher <= 2147483647:
        parser.error('教师 ID 不合法')
    os.umask(0o077)
    try:
        supplied = receipts(args.receipts)
        db = sqlite3.connect(args.db.resolve().as_uri() + '?mode=ro', uri=True)
        try:
            reports = list(compare(db, args.teacher, args.day, supplied))
        finally:
            db.close()
        with args.output.open('x', encoding='utf-8-sig', newline='') as f:
            writer = csv.writer(f)
            writer.writerow(['扣次号','任务号','输入','输出','参考微元','回执输入','回执输出','供应商微元','核对结果'])
            writer.writerows(reports)
        print(f'已生成 {len(reports)} 条核对记录，未更改原账本')
    except (OSError, ValueError, csv.Error, sqlite3.Error) as e:
        parser.error(str(e))


if __name__ == '__main__':
    main()
