#!/usr/bin/env python3
"""Fail closed on missing PortAudio, non-arm64 code, or developer-path dependencies."""
from pathlib import Path
import subprocess, sys
bundle = Path(sys.argv[1]).resolve()
binary = bundle / 'Contents/MacOS/ProdMeshCaption'
assert binary.is_file(), 'missing executable'
mach = []
for p in bundle.rglob('*'):
    if p.is_file() and 'Mach-O' in subprocess.check_output(['file','-b',str(p)],text=True):
        mach.append(p)
assert mach, 'no native code'
assert any('portaudio' in p.name.lower() for p in mach), 'PortAudio was not bundled'
for p in mach:
    arch = subprocess.check_output(['lipo','-archs',str(p)],text=True).split()
    assert 'arm64' in arch, f'{p.name}: no arm64 slice'
    lines = subprocess.check_output(['otool','-L',str(p)],text=True).splitlines()[1:]
    for line in lines:
        dep = line.strip().split(' (')[0]
        assert dep.startswith(('/System/Library/', '/usr/lib/', '@rpath/', '@loader_path/', '@executable_path/')), f'external dependency: {p.name}: {dep}'
        if dep.startswith('@executable_path/'):
            assert (binary.parent / dep[len('@executable_path/'):]).exists(), f'missing {dep}'
        if dep.startswith('@loader_path/'):
            assert (p.parent / dep[len('@loader_path/'):]).exists(), f'missing {dep}'
        if dep.startswith('@rpath/'):
            assert (bundle / 'Contents/Frameworks' / dep[len('@rpath/'):]).exists(), f'unresolved framework {dep}'
print(f'PASS bundle audit: {len(mach)} native files, arm64 and bundled PortAudio')
