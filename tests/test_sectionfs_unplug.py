# SPDX-License-Identifier: GPL-2.0
"""Exercise materialized driver callbacks against a simulated DRM device."""
import os
import re
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest


def prepare(tmp):
    root = Path(__file__).resolve().parents[1] / 'kernel-modules'
    out = Path(tmp) / 'modules'
    subprocess.run([sys.executable, root / 'sectionfs/prepare.py', root / 'reference-6.18', out],
                   stdout=subprocess.PIPE, check=True)
    return out


class SectionFSTests(unittest.TestCase):
    def test_primary_format_negotiation(self):
        cc = shlex.split(os.environ.get('HOSTCC', 'cc'))
        if not shutil.which(cc[0]) or not shutil.which('patch'):
            if 'LIBDRM_TEST_FLAGS' in os.environ:
                self.fail('The libdrm iterator test requires a C compiler and patch')
            self.skipTest('Requires a C compiler and patch')
        with tempfile.TemporaryDirectory() as tmp:
            gpu = prepare(tmp) / 'gpu'
            plane = (gpu / 'virtgpu_plane.c').read_text()
            driver = (gpu / 'virtgpu_drv.h').read_text()
            policy = (gpu / 'kernel-plane.inc').read_text()

            def block(text, start, stop):
                a = text.index(start)
                return text[a:text.index(stop, a)]

            arrays = '\n'.join(block(plane, 'static const uint32_t ' + name + '[]', '};') + '};'
                               for name in ('virtio_gpu_formats', 'wsx_primary_formats', 'virtio_gpu_cursor_formats'))
            arrays = arrays.replace('DRM_FORMAT_HOST_', 'DRM_FORMAT_')
            names = sorted(set(re.findall(r'DRM_FORMAT_\w+', arrays)))
            declarations = '#ifndef TEST_LIBDRM\nenum { ' + ', '.join(names) + ' };\n#endif\n' + arrays
            declarations += block(driver, 'static inline bool wsx_opaque_modifier_negotiated', 'int wsx_opaque_describe_gem')
            declarations += block(policy, 'static bool wsx_plane_format_supported', 'static int wsx_plane_check_opaque')
            select = block(plane, 'const u64 *modifiers = NULL;', 'plane = drmm_universal_plane_alloc')
            select = re.sub(r'funcs = &virtio_gpu_\w+;', '', select)
            fixture = Path(__file__).with_name('sectionfs-formats.c').read_text()
            source = Path(tmp) / 'formats.c'
            source.write_text(fixture.replace('/* DRIVER_FORMATS */', declarations)
                              .replace('/* DRIVER_SELECT */', select))
            binary = Path(tmp) / 'formats'
            command = [*cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', gpu, source, '-o', binary]
            subprocess.run(command, check=True)
            subprocess.run([binary], check=True, timeout=10)
            if 'LIBDRM_TEST_FLAGS' in os.environ:
                flags = shlex.split(os.environ['LIBDRM_TEST_FLAGS'])
                subprocess.run([*command, '-DTEST_LIBDRM', *flags], check=True)
                subprocess.run([binary], check=True, timeout=10)

    def test_postclose_precedes_unplug_on_managed_devices(self):
        cc = shlex.split(os.environ.get('HOSTCC', 'cc'))
        if not shutil.which(cc[0]) or not shutil.which('patch'):
            self.skipTest('Requires a C compiler and patch')
        with tempfile.TemporaryDirectory() as tmp:
            out = prepare(tmp)
            driver = (out / 'gpu/virtgpu_drv.c').read_text()
            start = driver.index('static void virtio_gpu_remove(')
            end = driver.index('\n}', start) + 2
            source = Path(tmp) / 'remove.c'
            fixture = Path(__file__).with_name('sectionfs-unplug.c').read_text()
            source.write_text(fixture.replace('/* DRIVER_REMOVE */', driver[start:end]))
            binary = Path(tmp) / 'remove'
            subprocess.run([*cc, '-std=c11', '-Wall', '-Wextra', '-Werror', source, '-o', binary],
                           check=True)
            subprocess.run([binary], check=True, timeout=10)

    def test_dumb_create_pitch_overflow_and_handle_ownership(self):
        cc = shlex.split(os.environ.get('HOSTCC', 'cc'))
        if not shutil.which(cc[0]) or not shutil.which('patch'):
            self.skipTest('Requires a C compiler and patch')
        with tempfile.TemporaryDirectory() as tmp:
            gem = (prepare(tmp) / 'gpu/virtgpu_gem.c').read_text()
            start = gem.index('if (vgdev->wsx_window) {', gem.index('int virtio_gpu_mode_dumb_create('))
            end = gem.index('\n\tif (args->bpp != 32)', start)
            source = Path(tmp) / 'dumb.c'
            fixture = Path(__file__).with_name('sectionfs-dumb.c').read_text()
            source.write_text(fixture.replace('/* DUMB_CREATE */', gem[start:end]))
            binary = Path(tmp) / 'dumb'
            subprocess.run([*cc, '-std=c11', '-Wall', '-Wextra', '-Werror', source, '-o', binary],
                           check=True)
            subprocess.run([binary], check=True, timeout=10)

    def test_packed_scanout_channels_and_unaligned_rows(self):
        cc = shlex.split(os.environ.get('HOSTCC', 'cc'))
        if not shutil.which(cc[0]):
            self.skipTest('Requires a C compiler')
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / 'packed'
            source = Path(__file__).with_name('sectionfs-packed.c')
            subprocess.run([*cc, '-std=c11', '-Wall', '-Wextra', '-Werror', source, '-o', binary],
                           check=True)
            subprocess.run([binary], check=True, timeout=10)

    def test_atomic_color_admission(self):
        cc = shlex.split(os.environ.get('HOSTCC', 'cc'))
        if not shutil.which(cc[0]) or not shutil.which('patch'):
            self.skipTest('Requires a C compiler and patch')
        with tempfile.TemporaryDirectory() as tmp:
            out = prepare(tmp)
            display = (out / 'gpu/virtgpu_display.c').read_text()
            start = display.index('static int wsx_atomic_check(')
            end = display.index('\n}', start) + 2
            fixture = Path(__file__).with_name('sectionfs-color.c').read_text()
            source = Path(tmp) / 'color.c'
            source.write_text(fixture.replace('/* DRIVER_CHECK */', display[start:end]))
            binary = Path(tmp) / 'color'
            subprocess.run([*cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', out,
                            source, '-o', binary], check=True)
            subprocess.run([binary], check=True, timeout=10)

    def test_nonblocking_snapshot_and_copy_lifetime(self):
        cc = shlex.split(os.environ.get('HOSTCC', 'cc'))
        if not shutil.which(cc[0]) or not shutil.which('patch'):
            self.skipTest('Requires a C compiler and patch')
        with tempfile.TemporaryDirectory() as tmp:
            out = prepare(tmp)
            driver = (out / 'wsx-cpu.inc').read_text()
            header = (out / 'gpu/virtgpu_drv.h').read_text()
            states = header[header.index('enum wsx_cpu_phase {'):header.index('#define to_virtio_gpu_plane_state')]
            callbacks = driver[driver.index('static void wsx_cpu_phase('):]
            fixture = Path(__file__).with_name('sectionfs-cpu-copy.c').read_text()
            source = Path(tmp) / 'copy.c'
            source.write_text(fixture.replace('/* PROVIDER_STATES */', states)
                               .replace('/* PROVIDER_COPY */', callbacks))
            patterns = Path(__file__).resolve().parents[1] / 'integration/graphics-kms'
            binary = Path(tmp) / 'copy'
            subprocess.run([*cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-I', out,
                            '-I', patterns, source, '-o', binary], check=True)
            subprocess.run([binary], check=True, timeout=10)

    def test_linear_framebuffer_excludes_descriptor_publication(self):
        cc = shlex.split(os.environ.get('HOSTCC', 'cc'))
        if not shutil.which(cc[0]) or not shutil.which('patch'):
            self.skipTest('Requires a C compiler and patch')
        with tempfile.TemporaryDirectory() as tmp:
            gpu = prepare(tmp) / 'gpu'
            display = (gpu / 'virtgpu_display.c').read_text()
            ioctl = (gpu / 'kernel-ioctl.inc').read_text()
            queue = (gpu / 'kernel-vq.inc').read_text()
            start = queue.index('if (reply->magic!=WSX_OPAQUE_MAGIC')
            disposition = queue[start:queue.index('\nout:', start)]
            start = queue.index('int wsx_opaque_scanout(')
            present = queue[start:queue.index('\n}', start) + 2]
            helpers = display[display.index('static int wsx_hold_linear_fb('):
                              display.index('static const struct drm_framebuffer_funcs')]
            start = display.index('if (vgfb->wsx_opaque && vgfb->base.modifier')
            resolve = display[start:display.index('ret = drm_framebuffer_init(', start)]
            describe = display[display.index('static int wsx_describe_fb('):
                               display.index('static struct drm_framebuffer *\nvirtio_gpu_user_framebuffer_create')]
            start = display.index('static struct drm_framebuffer *\nvirtio_gpu_user_framebuffer_create')
            addfb = display[start:display.index('\n}', start) + 2]
            header = (gpu / 'virtgpu_drv.h').read_text()
            start = header.index('static inline u32 wsx_framebuffer_vk_format(')
            vk_format = header[start:header.index('\n}', start) + 2]
            start = display.index('if (vgdev->wsx_window && !opaque) {', display.index('fb = kzalloc(sizeof(*fb)'))
            create = display[start:display.index('\n}', start)]
            scanout = header[header.index('static inline bool wsx_scanout_vk_format('):
                             header.index('static inline u32 wsx_framebuffer_vk_format(')]
            exchange = ioctl[ioctl.index('int wsx_opaque_describe_gem('):ioctl.index('static int wsx_opaque_query_ioctl(')]
            start = ioctl.index('ret=dma_resv_lock(obj->resv,NULL);')
            publish = ioctl[start:ioctl.index('\n}', start)]
            self.assertIn('.destroy = virtio_gpu_fb_destroy,', display)
            core = (gpu.parent / 'kms/drm_framebuffer.c').read_text()
            removal = core[core.index('void drm_framebuffer_remove(struct drm_framebuffer *fb)'):
                           core.index('EXPORT_SYMBOL(drm_framebuffer_remove)')]
            close = core[core.index('struct drm_mode_rmfb_work {'):core.index('/**\n * drm_mode_getfb -')]
            release = core[core.index('void drm_fb_release(struct drm_file *priv)'):
                           core.index('void drm_framebuffer_free(struct kref *kref)')]
            fixture = Path(__file__).with_name('sectionfs-layout.c').read_text()
            source = Path(tmp) / 'layout.c'
            source.write_text(fixture.replace('/* HELPERS */', helpers)
                              .replace('/* DRM_LIFETIME */', removal + close + release)
                              .replace('/* EXCHANGE */', scanout + exchange + '\n' + present)
                              .replace('/* DISPOSITION */', disposition)
                              .replace('/* RESOLVE */', resolve).replace('/* DESCRIBE */', describe)
                              .replace('/* CREATE */', create).replace('/* PUBLISH */', publish)
                              .replace('/* VK_FORMAT */', vk_format).replace('/* ADDFB */', addfb))
            binary = Path(tmp) / 'layout'
            subprocess.run([*cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-pthread',
                            '-I', gpu, source, '-o', binary], check=True)
            subprocess.run([binary], check=True, timeout=15)
