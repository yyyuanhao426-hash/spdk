#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Exercise real target probe and drain functions without a URMA device."""
from pathlib import Path
import argparse
import re
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[2]
def extract(source,name):
 match=re.search(r'^static [^\n]*\n'+name+r'\(',source,re.M)
 assert match,name
 begin=source.index('{',match.start());end=begin+1;depth=1
 while depth:
  depth+=(source[end]=='{')-(source[end]=='}');end+=1
 return source[match.start():end]+'\n'
p=argparse.ArgumentParser();p.add_argument('--sanitize',action='store_true');args=p.parse_args()
s=(ROOT/'lib/nvmf/urma.c').read_text()
fns=''.join(extract(s,n) for n in ('nvmf_urma_record_recv_poll','nvmf_urma_recv_drain_unlock','nvmf_urma_qpair_quiesce_receives'))
with tempfile.TemporaryDirectory(prefix='spdk-tail-probe-') as tmp:
 c=Path(tmp)/'test.c';exe=Path(tmp)/'test'
 c.write_text((ROOT/'test/urma/tail_probe.c').read_text().replace('/* REAL_FUNCTIONS */',fns))
 flags=['-std=gnu11','-Wall','-Wextra','-Werror','-Wno-unused-parameter','-Wno-misleading-indentation']
 if args.sanitize:flags+=['-fsanitize=address,undefined','-fno-omit-frame-pointer']
 subprocess.run(['cc',*flags,str(c),'-o',str(exe)],check=True)
 subprocess.run([str(exe)],check=True)
