#!/usr/bin/env python3
"""Exercise samples through the real JSONL emitter, including invalid UTF-8."""
import json
import subprocess
import sys

exe = sys.argv[1]
good = [b' {\n "value": "caf\xc3\xa9", "x": [1, true, null]\n } ',
        br'{"x":"quote\" backslash\\ space \t \n \u00e9"}',
        '{"x":"\x7f😀"}'.encode()]
bad = [b'{"x":"\xc0\xaf"}', b'{"x":"\xed\xa0\x80"}',
       b'{"x":"\xf4\x90\x80\x80"}', b'{"x":"\xe2\x82"}',
       b'{"x":"\\\x00"}', b'{"x":"\n"}', b'[]', b'{} {}',
       b'{"x":01}']
for payload in good + bad:
    out = subprocess.check_output([str(exe)], input=payload)
    assert out.count(b'\n') == 1, out
    record = json.loads(out)
    assert record['samples'] == (json.loads(payload) if payload in good else None)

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
print('Telemetry UTF-8 validation and single-line emission passed.')
