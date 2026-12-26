"""Compile the Windows GPU probe and the consent-based driver installer."""
from pathlib import Path
import argparse, hashlib, struct, subprocess

p=argparse.ArgumentParser()
p.add_argument('--bin',type=Path,required=True)
args=p.parse_args()
here=Path(__file__).resolve().parent
out=here.parents[1]/'build'/'bench'
out.mkdir(parents=True,exist_ok=True)
def build(name,src,arch,libs):
    dest=out/(name+'.exe')
    subprocess.run([args.bin/(arch+'-w64-mingw32-clang++.exe'),'-std=c++17','-O2','-static','-Wall','-Wextra',
                    '-Werror','-Wl,--no-insert-timestamp','-mwindows','-municode','-D_UNICODE','-DUNICODE',
                    here/src,'-o',dest,*libs,'-lwinhttp','-lshell32','-luser32','-lgdi32','-lole32'],check=True)
    data=dest.read_bytes()
    assert struct.unpack_from('<H',data,struct.unpack_from('<I',data,60)[0]+4)[0]==(0xaa64 if arch=='aarch64' else 0x8664)
    h=hashlib.sha256(data).hexdigest()
    (out/(name+'-SHA256.txt')).write_text(h+'  '+dest.name+'\n',encoding='ascii')
    print(name,h)
for arch,suffix in [('aarch64','ARM64'),('x86_64','x64')]:
    build('AdapterProbe-'+suffix,'adapter_probe.cpp',arch,['-ld3d11','-ldxgi','-ld3dcompiler_47','-luuid'])
build('Setup3D','driver_setup.cpp','aarch64',['-lsetupapi','-lbcrypt'])
