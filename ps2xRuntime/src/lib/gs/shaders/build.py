"""Compiles the programs of gs_native.h into gs_native_shaders.h. Needs the Vulkan SDK; only to be run when they change."""
import os, pathlib, struct, subprocess, tempfile
here = pathlib.Path(__file__).parent
sdk = pathlib.Path(os.environ.get('VULKAN_SDK') or max(pathlib.Path('C:/VulkanSDK').iterdir())) / 'Bin'
text = ['#pragma once', '', '#include <cstdint>', '', '// Made by shaders/build.py from native.vert and native.frag.', 'namespace ps2gs::shaders', '{']
with tempfile.TemporaryDirectory() as folder:
    for source, name, options in (('native.vert', 'kNativeVertex', []), ('native.frag', 'kNativeFragment', []), ('native.frag', 'kNativeSampleFragment', ['-DEACH_SAMPLE']),
                                  ('native.frag', 'kNativePaletteFragment', ['-DTHROUGH_PALETTE'])):
        out = pathlib.Path(folder) / (source + '.spv')
        subprocess.run([str(sdk / 'glslangValidator'), '-V', '--target-env', 'vulkan1.1', *options, '-o', str(out), str(here / source)], check=True, stdout=subprocess.DEVNULL)
        subprocess.run([str(sdk / 'spirv-opt'), '-O', '-o', str(out), str(out)], check=True)
        words = struct.unpack('<%dI' % (out.stat().st_size // 4), out.read_bytes())
        text.append('    constexpr uint32_t %s[] = {' % name)
        text += ['        ' + ' '.join('0x%08xu,' % w for w in words[i:i + 10]) for i in range(0, len(words), 10)]
        text.append('    };')
text += ['}', '']
(here.parent / 'gs_native_shaders.h').write_text('\n'.join(text), newline='\n')
print('gs_native_shaders.h written')
