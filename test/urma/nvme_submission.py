#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Test actual takeover option generation and startup ordering without hardware."""
import json,os,re,subprocess,tempfile,unittest
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
SOURCE=(ROOT/'target_nvme_takeover.sh').read_text()
def function(name):return re.search(r'^'+name+r'\(\) \{.*?^\}',SOURCE,re.S|re.M).group()
class NvmeSubmissionTests(unittest.TestCase):
 def test_only_submission_field_is_sent_before_start_init_and_attach(self):
  start=SOURCE.index('\nconfigure_nvme_submission || abort')
  self.assertLess(start,SOURCE.index('    run_rpc framework_start_init'))
  self.assertLess(start,SOURCE.index('        run_rpc bdev_nvme_attach_controller'))
  with tempfile.TemporaryDirectory() as tmp:
   root=Path(tmp);module=root/'python/spdk/rpc';module.mkdir(parents=True)
   (module/'client.py').write_text('''import json
class JSONRPCClient:
 def __init__(self,socket): assert socket == '/tmp/test-spdk.sock'
 def __enter__(self): return self
 def __exit__(self,*args): pass
 def call(self,method,params):
  assert method == 'bdev_nvme_set_options'
  print(json.dumps(params))
  return True
''')
   code=function('validate_nvme_submission')+'\n'+function('configure_nvme_submission')+'\nconfigure_nvme_submission'
   for value in (None,'0','1','${NOF_NVME_DELAY_CMD_SUBMIT}','-1','2'):
    with self.subTest(value=value):
     env={k:v for k,v in os.environ.items() if k!='NOF_NVME_DELAY_CMD_SUBMIT'}
     env.update(SPDK_DIR=tmp,RPC_SOCKET='/tmp/test-spdk.sock')
     if value is not None:env['NOF_NVME_DELAY_CMD_SUBMIT']=value
     result=subprocess.run(['bash','-eu','-c','info() { :; }\n'+code],env=env,text=True,capture_output=True)
     if value not in (None,'0','1'):
      self.assertNotEqual(result.returncode,0);self.assertEqual(result.stdout,'');continue
     self.assertEqual(result.returncode,0,result.stderr)
     self.assertEqual(json.loads(result.stdout),{'delay_cmd_submit':value!='0'})
if __name__=='__main__':unittest.main()
