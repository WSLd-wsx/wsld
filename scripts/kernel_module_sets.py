"""Recognize the complete legacy and SectionFS Guest module groups."""
LEGACY = ('drm_kms_helper.ko', 'virtio_dma_buf.ko', 'virtio-gpu.ko',
          'virtio_msg.ko', 'virtio_msg_vsock.ko', 'wsx_virtio_msg_pci.ko')
SECTIONFS = (*LEGACY[:4], 'wsx_sectionfs.ko')


def module_names(names):
    actual = set(names)
    for group in (LEGACY, SECTIONFS):
        if actual == set(group):
            return group
    raise ValueError('Incomplete or mixed Guest module group')


def directory_module_names(directory):
    return module_names(path.name for path in directory.glob('*.ko'))
