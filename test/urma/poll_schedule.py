#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Exercise extracted production target scheduling without URMA hardware."""
from pathlib import Path
import argparse,re,subprocess,tempfile
ROOT=Path(__file__).resolve().parents[2]
def extract(s,name):
 m=re.search(r'^static [^\n]*\n'+re.escape(name)+r'\(',s,re.M)
 if m is None:return None
 start=m.start();i=s.index('{',start);depth=1;j=i+1
 while depth:
  depth+=(s[j]=='{')-(s[j]=='}');j+=1
 return s[start:j]+'\n'
p=argparse.ArgumentParser();p.add_argument('--sanitize',action='store_true');args=p.parse_args()
s=(ROOT/'lib/nvmf/urma.c').read_text();names=['nvmf_urma_response_retry_update','nvmf_urma_response_wait_begin','nvmf_urma_response_wait_end','nvmf_urma_poll_group_remove','nvmf_urma_retry_responses_limit','nvmf_urma_retry_responses','nvmf_urma_poll_retry_responses','nvmf_urma_control_poll','nvmf_urma_poll_group_poll']
fast=extract(s,names[0]) is not None
code=(ROOT/'test/urma/poll_schedule.c').read_text().replace('/* REAL_FUNCTIONS */',''.join(extract(s,n) for n in (names if fast else names[-1:])))
with tempfile.TemporaryDirectory(prefix='spdk-poll-schedule-') as d:
 c=Path(d)/'test.c';c.write_text(code);exe=Path(d)/'test'
 flags=['-std=gnu11','-Wall','-Wextra','-Werror','-Wno-unused-function','-Wno-unused-parameter','-Wno-unused-variable']
 if fast:flags+=['-DHAVE_FAST_SCHEDULE']
 if args.sanitize:flags+=['-fsanitize=address,undefined','-fno-omit-frame-pointer']
 subprocess.run(['cc',*flags,str(c),'-o',str(exe)],check=True)
 subprocess.run([str(exe)],check=True)
