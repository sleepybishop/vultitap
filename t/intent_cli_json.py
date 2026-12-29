#!/usr/bin/env python3
"""Exercise DATA record JSONL emission, including UTF-8 and control escaping."""
import json
import subprocess
import sys

exe = sys.argv[1]
good = [b' {\n "value": "caf\xc3\xa9", "x": [1, true, null]\n } ',
        br'{"x":"quote\" backslash\\ space \t \n \u00e9"}',
        '{"x":"\x7f😀"}'.encode()]
for payload in good:
    out = subprocess.check_output([str(exe)], input=payload)
    assert out.count(b'\n') == 1, out
    record = json.loads(out)
    assert record['data'] == payload.decode('utf-8'), record

bad = [b'{"x":"\xc0\xaf"}', b'{"x":"\xed\xa0\x80"}',
       b'{"x":"\xf4\x90\x80\x80"}', b'{"x":"\xe2\x82"}',
       b'{"x":"\\\x00"}']
for payload in bad:
    out = subprocess.check_output([str(exe)], input=payload)
    assert out.count(b'\n') == 1, out
    record = json.loads(out)
    assert isinstance(record['data'], str) and record['bytes'] == len(payload), record

out = subprocess.check_output([str(exe), 'café', 'cam-😀'], input=b'{"ok":true}')
record = json.loads(out)
assert record['track'] == 'café', record
assert record['stream'] == 'cam-😀', record

out = subprocess.check_output([str(exe), '--catalog', 'café', 'cam-😀'], input=b'')
cat = json.loads(out)
assert cat['tracks'][0]['name'] == 'café', cat
assert cat['tracks'][0]['label'] == 'cam-😀', cat

out = subprocess.check_output([str(exe), b'bad\xffname'], input=b'{"ok":true}')
record = json.loads(out)
assert record['track'] == 'bad\ufffdname', record
print('DATA UTF-8 escaping and single-line JSONL emission passed.')
