#!/usr/bin/env python3
"""Read-only DRM MSM GET_PARAM capability snapshot. No GEM allocation/submission."""
import fcntl
import glob
import json
import os
import struct

reports = []
# drm_msm_param: uint32 pipe, uint32 param, uint64 value; DRM_IOWR('d',0x40,16).
request = (3 << 30) | (16 << 16) | (ord('d') << 8) | 0x40
for path in sorted(glob.glob('/dev/dri/renderD*')):
    try:
        fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC)
        try:
            item = {'node': path, 'source': 'DRM_IOCTL_MSM_GET_PARAM'}
            for name, param in [('gpu_id', 1), ('gmem_bytes', 2), ('chip_id', 3)]:
                packet = bytearray(struct.pack('<IIQ', 0x10, param, 0))
                fcntl.ioctl(fd, request, packet, True)
                item[name] = struct.unpack('<IIQ', packet)[2]
            reports.append(item)
        finally:
            os.close(fd)
    except OSError as exc:
        reports.append({'node': path, 'error': str(exc)})
print(json.dumps(reports, indent=2))
