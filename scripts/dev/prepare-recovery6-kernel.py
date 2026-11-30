from pathlib import Path
import json,subprocess,struct,hashlib,lzma,os,tomllib
usb=os.environ.get('ERHAI_USB_CANDIDATE')=='1'
probe=os.environ.get('ERHAI_MUX_PROBE')=='1'
r=Path(os.environ.get('ERHAI_RECOVERY') or '/root/erhai-ram-recovery-v2')
d=r/(os.environ.get('ERHAI_VARIANT') or ('recovery7-usb' if usb else 'recovery6-user-progress'));d.mkdir(exist_ok=True)
cmd=json.loads((r/'amfi/prelink-command.json').read_text());cmd[cmd.index('--output')+1]=str(d/'kernel.macho')
if kernel_input := os.environ.get('ERHAI_KERNEL_INPUT'):
    cmd[cmd.index('--kernel')+1] = str(Path(kernel_input).resolve(strict=True))
cmd+=['--early-security-init','com.apple.driver.AppleMobileFileIntegrity=0xfffffff005ab4ae0']
if usb:
    cmd+=['--root','com.apple.driver.AppleUSBXDCI','--root','com.apple.driver.AppleUSBDeviceMux']
if os.environ.get('ERHAI_CPU_DISPLAY') == '1':
    profile = Path(os.environ.get('ERHAI_BASELINE') or (Path(__file__).parent / 'erhai-public-baseline')) / 'board.toml'
    for bundle in tomllib.loads(profile.read_text())['kernel']['prelink']['roots']:
        if bundle not in cmd:
            cmd += ['--root', bundle]
assert not (d/'kernel.macho').exists()
subprocess.run(cmd,cwd='/root/unixnu-pinned/out/erhai/tree',check=True)
b=bytearray((d/'kernel.macho').read_bytes()); original=hashlib.sha256(b).hexdigest()
segments=[];off=32
for i in range(struct.unpack_from('<I',b,16)[0]):
 kind,n=struct.unpack_from('<II',b,off)
 if kind==25:
  va,sz,fo,fs=struct.unpack_from('<QQQQ',b,off+24);segments.append((va,fo,fs))
 off+=n
def offset(va,n):
 for base,fo,fs in segments:
  if base<=va and va-base+n<=fs:return fo+va-base
 raise ValueError(hex(va))
def patch(va,expected,replacement):
 at=offset(va,len(expected)*4);assert struct.unpack_from('<'+'I'*len(expected),b,at)==tuple(expected),hex(va)
 struct.pack_into('<'+'I'*len(replacement),b,at,*replacement)
 return {'va':hex(va),'before':[hex(x) for x in expected],'after':[hex(x) for x in replacement]}
# Board has no Apple PMGR hardware. Preserve AMFI's real interface and signature
# parsing; make only the PMGR register adapters inert and the missing-nub branch
# unwind through the function's own normal epilogue. Exact known iPad7,1 ABI.
patches=[]
patches.append(patch(0xfffffff004a24adc,[0xf9404400,0xb4000080,0xf9400008,0xf9450101,0xd61f0020],[0x52800000,0xd65f03c0]))
patches.append(patch(0xfffffff004a230ec,[0xf9404400,0xb4000080,0xf9400008,0xf9450502,0xd61f0040],[0xd65f03c0]))
a=0xfffffff004aaecfc;t=0xfffffff004aaec4c;branch=0x14000000|(((t-(a+4))//4)&0x3ffffff)
patches.append(patch(a,[0xaa1503e0,0xaa1503e1],[0x52800000,branch]))
(d/'kernel.compat.macho').write_bytes(b)
c=lzma.compress(b,format=lzma.FORMAT_ALONE,preset=6);c=c[:5]+len(b).to_bytes(8,'little')+c[13:]
assert lzma.decompress(c)==b
(d/'kernel.compressed').write_bytes(b'ERHLZMA1'+c)
meta={'source_native_kernel_unchanged':True,'prelink_sha256':original,'patched_sha256':hashlib.sha256(b).hexdigest(),'compressed_bytes':len(c)+8,'patches':patches,'reference':'https://github.com/Axiang-dev/UniXNU-caihong/blob/main/scripts/patch-amfi-pmgr-name.py','scope':'RAM recovery only; PMGR hardware adapters inert; AMFI interface initializer restored'}
(d/'compatibility.json').write_text(json.dumps(meta,indent=2));print(json.dumps(meta,indent=2))
