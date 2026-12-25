#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD
tools="$root/build/tools"
mkdir -p "$tools"
blood=${BLOOD:-"$tools/blood"}
if [[ ${1:-} == --bootstrap ]]; then
    [[ $(uname -m) == x86_64 ]] || { echo "Bootstrap requires x86-64" >&2; exit 1; }
    (
        cd "$tools"
        archive=blood-0.0.22-linux-x86_64.tar.gz
        gpu=wgpu-linux-x86_64-release.zip
        [[ -f $archive ]] || curl -fLO "https://github.com/anomalyco/blood/releases/download/v0.0.22/$archive"
        [[ -f $gpu ]] || curl -fLO "https://github.com/gfx-rs/wgpu-native/releases/download/v29.0.1.1/$gpu"
        echo "f2189452575967f00d754e8a9c67dc6a915f9d8e8110b65514dcf52547e20b7b  $archive" | sha256sum -c
        echo "95a4d90c071005a98d03eab348beaa6b07e16eb00d1dcdb9f8348f75eb97ec5a  $gpu" | sha256sum -c
        tar xf "$archive"
        unzip -qo "$gpu"
    )
    shift
fi
if [[ ! -x $blood ]]; then blood=$(command -v blood || { echo "Run $0 --bootstrap first" >&2; exit 1; }); fi
export TMPDIR="$root/build"
export PATH="$tools:$PATH"
(cd blood && "$blood" pkg fetch)

# Blood 0.0.22 forbids the UI package's ELF dependency directives in fetched C
# sources. Build the verified packages as workspace members on Linux.
stage="$root/build/linux"
mkdir -p "$stage"
python3 - "$stage" <<'PY'
from pathlib import Path
import json, re, shutil, sys, subprocess, shlex
stage = Path(sys.argv[1])
def copy(src, dest):
    if dest.exists():
        shutil.rmtree(dest)
    ignore = ['.blood', 'package.lock']
    if dest != stage/'app':
        ignore.append('*_tests.blood')
    shutil.copytree(src, dest, ignore=shutil.ignore_patterns(*ignore))
    for folder in [dest, *dest.rglob('*')]:
        if folder.is_dir():
            folder.chmod(0o755)
copy('blood', stage/'app')
manifest = stage/'app/package.blood'
text = re.sub(r', source: \.Blood|, allow_callbacks: \[[^]]*\]', '', manifest.read_text())
flags = shlex.split(subprocess.check_output(['pkg-config', '--cflags-only-I', 'webkit2gtk-4.1', 'libsecret-1'], text=True))
manifest.write_text(text.replace('linux: Link {', 'linux: Link { c_flags: '+json.dumps(flags)))
members = ['app']
for digest, path in re.findall(r'hash: "blake3:(\w+)"\s+path: "([^"]+)"', Path('blood/package.lock').read_text()):
    copy(Path('blood/.blood/pkgs')/digest, stage/path)
    package = stage/path/'package.blood'
    package.chmod(0o644)
    package.write_text(re.sub(r'^\s*(test_deps:|Batch \{ name: "tests").*$', '', package.read_text(), flags=re.M))
    members.append(path)
ui = stage/'pkg/ui/package.blood'
tools = stage.parent/'tools'
if (tools/'lib/libwgpu_native.a').exists():
    copy(tools/'include/webgpu', ui.parent/'linux/webgpu')
    shutil.copyfile(tools/'lib/libwgpu_native.a', ui.parent/'linux/libwgpu_native.a')
    ui.write_text(ui.read_text().replace('linux: Link {', 'linux: Link { lib_dirs: ["linux"]'))
(stage/'workspace.blood').write_text('Workspace { members: '+json.dumps(members)+' }\n')
PY
cd "$stage"
"$blood" build poscar.main -o "$root/build/poscar-bin"
install -m 755 "$root/scripts/poscar-linux" "$root/build/poscar"
cp "$root/Resources/Mascot.png" "$root/build/"
if [[ ${1:-} == --test ]]; then
    "$blood" build poscar.rehearsal.main -o "$root/build/rehearsal"
    "$blood" test poscar
    python3 "$root/scripts/test-linux.py"
fi
