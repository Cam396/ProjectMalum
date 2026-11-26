"""Pinned full-system static trust and native-policy initialization for lab kernels."""
from pathlib import Path
import hashlib,importlib.util,json,plistlib,struct,subprocess
DIGEST='8d2711bbafc84ec6dd294787788a024b324a300c5e9e14a7f014180f28c1e1b88450f24e8f7a5be59401cf31dfb01b3a'
LAUNCHD='7da8f1259b687e7532d312aaea7f3f9c4bdb165a'
def build(root,output,compiler_flags,source_marker,object_marker):
 arm=root/'arm64';native=arm/'build/recovery-native-sandbox-85'
 manifest=plistlib.loads((arm/'downloads/bigsur-11.6-20G165/BuildManifest.plist').read_bytes())
 digests={x['Manifest']['StaticTrustCache']['Digest'].hex() for x in manifest['BuildIdentities'] if 'StaticTrustCache' in x['Manifest']}
 assert DIGEST in digests
 original=(arm/'build/bigsur-kc-20g165/018-62224-020.dmg.trustcache').read_bytes()
 assert hashlib.sha384(original).hexdigest()==DIGEST
 spec=importlib.util.spec_from_file_location('recovery_tc_parser',native/'build-recovery-static-trust.py')
 module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
 tag,outer,end=module.der_tlv(original,0);assert tag==0x30 and end==len(original)
 offset=0
 for expected in (b'IM4P',b'trst',b'1'):
  tag,value,offset=module.der_tlv(outer,offset);assert tag==0x16 and value==expected
 tag,cache,end=module.der_tlv(outer,offset);assert tag==4 and end==len(outer)
 version,uuid,count=struct.unpack_from('<I16sI',cache)
 assert version==1 and count==15920 and len(cache)==24+22*count
 records=[cache[24+i*22:46+i*22] for i in range(count)]
 assert all(a[:20]<b[:20] or a==b for a,b in zip(records,records[1:]))
 assert all(x[20] in (1,2,3,4) and x[21] in (0,1) for x in records)
 launchd=bytes.fromhex(LAUNCHD);assert launchd+b'\x02\x00' in records
 miss=launchd[:-1]+bytes([launchd[-1]^1]);assert all(x[:20]!=miss for x in records)
 binary=output/'installed-static-trust.bin';binary.write_bytes(cache)
 asm=output/'installed-static-trust-data.S'
 asm.write_text('.section __TEXT,__rvn_recoverytc,regular\n.p2align 3\n.private_extern _rvn_recovery_cache_begin, _rvn_recovery_cache_end\n_rvn_recovery_cache_begin:\n.incbin "'+str(binary)+'"\n_rvn_recovery_cache_end:\n')
 data=output/'installed-static-trust-data.o'
 subprocess.run(['clang','-target','aarch64-apple-darwin19.6','-c',str(asm),'-o',str(data)],check=True)
 text=(native/'recovery-static-trust.c').read_text()
 text=text.replace('#include <sys/csr.h>','#include <pexpert/pexpert.h>')
 text=text.replace('    if (!cdhash || csr_check(CSR_ALLOW_DEVICE_CONFIGURATION) != 0)\n        return 0;',
 '''    int installed = 0;
    if (!cdhash || !PE_parse_boot_argn("rvn_ip", &installed, sizeof(installed)) || installed != 1)
        return 0;''')
 text=text.replace('Static, pinned Big Sur Recovery cache.','Static, pinned Big Sur installed-system cache.')
 text=text.replace('verified Recovery boot inputs.','verified 20G165 full-system trust-cache payload.')
 assert 'csr_check(' not in text
 trust=output/'installed-static-trust.c';trust.write_text(text)
 donor=(native/'donor-startup-check.c').read_text()
 a=donor.index('    uint8_t authd[CS_CDHASH_LEN] = {');b=donor.index('    int amfi =',a)
 donor=donor[:a]+'    uint8_t authd[CS_CDHASH_LEN] = {'+','.join(hex(x) for x in launchd)+'};\n    int installed = 0;\n    PE_parse_boot_argn("rvn_ip", &installed, sizeof(installed));\n'+donor[b:]
 donor=donor.replace('#include <sys/csr.h>','#include <sys/csr.h>\n#include <pexpert/pexpert.h>')
 donor=donor.replace('amfi || sandbox || !recovery || hit != 0x20001 || miss','amfi || sandbox || installed != 1 || hit != 0x20001 || miss')
 donor=donor.replace('RAVYN_NATIVE_DONOR_PREP','RAVYN_INSTALLED_POLICY_PREP').replace('authd=0x%x','launchd=0x%x')
 check=output/'installed-policy-startup.c';check.write_text(donor)
 replacements={str(native/'recovery-static-trust-data.o'):str(data)}
 for src,old in [(trust,'recovery-static-trust.o'),(check,'donor-startup-check-quarantine.o')]:
  obj=src.with_suffix('.o')
  flags=[str(src) if x==str(source_marker) else str(obj) if x==str(object_marker) else x for x in compiler_flags]
  subprocess.run(flags+['-DRVN_NATIVE_QUARANTINE=1'],cwd=arm/'build/xnu/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT',check=True)
  replacements[str(native/old)]=str(obj)
 (output/'installed-policy-inputs.json').write_text(json.dumps(dict(image4_sha384=DIGEST,cache_sha256=hashlib.sha256(cache).hexdigest(),entries=count,launchd_cdhash=LAUNCHD,miss_cdhash=miss.hex(),scope='Exact original full-system trust module; no Recovery-mode impersonation or arbitrary trust entries'),indent=2)+'\n')
 return replacements
