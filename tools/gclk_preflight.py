# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read-only GCLK resource inventory and SCMI baseline. Never accesses MMIO."""
import json
import plistlib
import struct
import subprocess


def registry(*args):
    root = plistlib.loads(subprocess.check_output(['/usr/sbin/ioreg', '-a', *args]))
    return [root] if isinstance(root, dict) else root


def resources(nodes):
    # Android SUN's cycle-counter child uses one address and one size cell.
    # Do not infer translation through parent buses or stage-2 permissions.
    for node in nodes:
        compat = node.get('compatible', b'')
        if isinstance(compat, str):
            compat = compat.encode()
        if isinstance(compat, bytes) and b'qcom,gclk' in compat.split(b'\0'):
            reg = node.get('reg')
            result = {'node': node.get('IORegistryEntryName'), 'layout': 'unknown'}
            if isinstance(reg, bytes) and len(reg) == 16:
                for order in ('>', '<'):
                    cells = struct.unpack(order + '4I', reg)
                    if cells == (0x18880400, 8, 0x19880400, 8):
                        result['layout'] = 'sun-candidate'
            yield result
        yield from resources(node.get('IORegistryEntryChildren', []))


def baseline(service):
    rows = []
    for domain in range(2):
        prefix = f'cpu{domain}-'
        fields = ('mask', 'fc-get', 'limits-stage', 'limits-boot-status',
                  'scmi-status', 'target-khz', 'current-khz', 'max-khz')
        row = {key: service.get(prefix + key) for key in fields}
        for key in ('limits-boot-status', 'scmi-status'):
            if isinstance(row[key], int):
                row[key] = ((row[key] + 2**31) % 2**32) - 2**31
        rows.append(row)
    return rows


def main():
    tree = registry('-p', 'IODeviceTree', '-l')
    if not tree:
        raise SystemExit('IODeviceTree unavailable')
    services = registry('-r', '-c', 'Sm8750Thermal', '-d', '1', '-l')
    if len(services) != 1:
        raise SystemExit('Expected one Sm8750Thermal service')
    print(json.dumps({'resources': list(resources(tree)), 'domains': baseline(services[0]),
                      'mmio': 'not attempted', 'access': 'unverified'}, indent=2))


if __name__ == '__main__':
    main()
