# Copies every non-system dylib the engine needs into Vectis Studio.app/Contents/Frameworks and rewrites install names
# so the app runs without Homebrew or the NDI SDK folder.
import subprocess, sys, os, shutil
exe, frameworks, ndi = sys.argv[1], sys.argv[2], sys.argv[3]
os.makedirs(frameworks, exist_ok=True)
def deps(path):
    out = subprocess.run(['otool', '-L', path], capture_output=True, text=True, check=True).stdout.splitlines()[1:]
    return [l.strip().split(' (')[0] for l in out]
def system(n): return n.startswith('/System/') or n.startswith('/usr/lib/')
def resolve(name, loader):
    if name == '@rpath/libndi.dylib': return ndi
    if name.startswith('@loader_path/'): return os.path.normpath(os.path.join(os.path.dirname(loader), name[13:]))
    if name.startswith('@rpath/'):  # homebrew libs referencing siblings
        cand = os.path.join(os.path.dirname(loader), name[7:])
        return cand if os.path.exists(cand) else None
    return name
done = {}
def process(path, loader_real):
    for d in deps(path):
        if system(d) or d.startswith('@executable_path'): continue
        src = resolve(d, loader_real)
        if not src or not os.path.exists(src): print('WARN unresolved', d); continue
        src = os.path.realpath(src); base = os.path.basename(src)
        if os.path.basename(d) != base: base = os.path.basename(d)   # keep the name the loader asks for (e.g. libssl.3.dylib)
        dst = os.path.join(frameworks, base)
        if base not in done:
            shutil.copy2(src, dst); os.chmod(dst, 0o755); done[base] = src
            subprocess.run(['install_name_tool', '-id', '@rpath/' + base, dst], check=True, capture_output=True)
            process(dst, src)   # recurse, resolving siblings relative to the original location
        subprocess.run(['install_name_tool', '-change', d, '@rpath/' + base, path], check=True, capture_output=True)
process(exe, exe)
# runtime search path: inside the bundle only
rp = subprocess.run(['otool', '-l', exe], capture_output=True, text=True).stdout.splitlines()
for i, l in enumerate(rp):
    if 'LC_RPATH' in l:
        path = rp[i + 2].split('path ')[1].split(' (offset')[0]
        subprocess.run(['install_name_tool', '-delete_rpath', path, exe], capture_output=True)
subprocess.run(['install_name_tool', '-add_rpath', '@executable_path/../Frameworks', exe], check=True)
for b in sorted(done): print('bundled', b)
