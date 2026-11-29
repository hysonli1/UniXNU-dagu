#!/usr/bin/env python3
"""Emit a hardware inventory for the base drivers from the stock device tree.

The tablet's stock FDT (inputs/stock.fdt) is the authoritative board description: it carries the
GPU/GMU/SMMU windows, the display and touch buses, the audio codec/macro nodes, the video and NPU
remoteproc entries, and the firmware file names each one expects. This tool prints a Markdown
report; redirect it to _work/archive/HW-INVENTORY.md.
"""
import os
import struct
import sys

FDT = os.environ.get('UNIXNU_STOCK_FDT', 'inputs/stock.fdt')


class Tree:
    def __init__(self, blob):
        (magic, total, off_struct, off_str, off_rsv, version,
         last_comp, boot_cpu, size_str, size_struct) = struct.unpack('>10I', blob[:40])
        if magic != 0xd00dfeed:
            sys.exit('not a device tree blob')
        self.blob = blob
        self.strings = off_str
        self.root = {'name': '/', 'props': {}, 'children': [], 'path': '/'}
        stack = [self.root]
        pos = off_struct
        while True:
            tag = struct.unpack('>I', blob[pos:pos + 4])[0]
            pos += 4
            if tag == 1:                                    # FDT_BEGIN_NODE
                end = blob.index(b'\0', pos)
                name = blob[pos:end].decode(errors='replace')
                pos = (end + 4) & ~3
                parent = stack[-1]
                node = {'name': name, 'props': {}, 'children': [], 'parent': parent,
                        'path': (parent['path'].rstrip('/') + '/' + name) if name else parent['path']}
                parent['children'].append(node)
                stack.append(node)
            elif tag == 2:                                  # FDT_END_NODE
                stack.pop()
            elif tag == 3:                                  # FDT_PROP
                length, name_off = struct.unpack('>II', blob[pos:pos + 8])
                pos += 8
                value = blob[pos:pos + length]
                pos = (pos + length + 3) & ~3
                end = blob.index(b'\0', self.strings + name_off)
                name = blob[self.strings + name_off:end].decode(errors='replace')
                stack[-1]['props'][name] = value
            elif tag == 9:
                break
        self.nodes = []
        self._walk(self.root)

    def _walk(self, node):
        self.nodes.append(node)
        for child in node['children']:
            self._walk(child)

    # ---- value decoding -------------------------------------------------
    @staticmethod
    def cstrs(value):
        out = []
        for chunk in value.split(b'\0'):
            if chunk:
                out.append(chunk.decode(errors='replace'))
        return out

    @staticmethod
    def u32s(value):
        return list(struct.unpack('>%dI' % (len(value) // 4), value[:len(value) // 4 * 4]))

    @staticmethod
    def cells(node, name, default):
        parent = node.get('parent')
        if not parent or name not in parent['props']:
            return default
        values = Tree.u32s(parent['props'][name])
        return values[0] if values else default

    @classmethod
    def reg(cls, node, value):
        ac, sc = cls.cells(node, '#address-cells', 2), cls.cells(node, '#size-cells', 2)
        parts = Tree.u32s(value)
        stride = ac + sc
        out = []
        for i in range(0, len(parts) - stride + 1, stride):
            address = 0
            for cell in parts[i:i + ac]:
                address = (address << 32) | cell
            size = 0
            for cell in parts[i + ac:i + stride]:
                size = (size << 32) | cell
            out.append((address, size))
        return out

    def phandle_path(self, phandle):
        for node in self.nodes:
            if self.u32s(node['props'].get('phandle', b'')) == [phandle] or \
               self.u32s(node['props'].get('linux,phandle', b'')) == [phandle]:
                return node['path']
        return f'phandle {phandle:#x}'


def show(node, keys=('compatible', 'reg', 'interrupts', 'interrupt-names', 'clock-names',
                     'power-domain-names', 'firmware-name', 'label', 'qcom,board-id',
                     'iommus', 'qcom,iommu-dma', 'qcom,iommu-dma-addr-pool', 'memory-region')):
    lines = [f'- `{node["path"]}`']
    for key in keys:
        if key not in node['props']:
            continue
        value = node['props'][key]
        if key == 'reg':
            rendered = ', '.join(f'0x{a:x}+0x{s:x}' for a, s in Tree.reg(node, value))
        elif key in ('compatible', 'clock-names', 'interrupt-names', 'power-domain-names',
                     'firmware-name', 'label'):
            rendered = ', '.join(Tree.cstrs(value))
        else:
            rendered = ' '.join(f'{x:#x}' for x in Tree.u32s(value))
        lines.append(f'    - {key}: `{rendered}`')
    return '\n'.join(lines)


SECTIONS = [
    ('GPU（kgsl/adreno）', ('adreno', 'kgsl', 'qcom,gpu', 'gpucc', 'qcom,gmu', 'zap')),
    ('GPU SMMU / TBU', ('smmu', 'tbu')),
    ('显示（mdss/dsi/panel）', ('mdss', 'dsi', 'panel', 'display', 'mdp', 'sde')),
    ('背光 / I2C', ('backlight', 'pwm', 'ktz', 'lm36', 'i2c')),
    ('触控 / SPI-QUP', ('touch', 'himax', 'goodix', 'focal', 'novatek', 'synaptics', 'spi')),
    ('音频（codec/macro/soundwire）', ('wcd', 'wsa', 'macro', 'soundwire', 'swr', 'i2s', 'audio')),
    ('DSP / 固件加载（PIL/remoteproc）', ('remoteproc', 'pil', 'adsp', 'cdsp', 'mpss', 'wpss', 'slpi')),
    ('视频编解码', ('venus', 'vidc', 'iris', 'video')),
    ('NPU / Hexagon', ('npu', 'hexagon', 'cdsp')),
    ('时钟/互连/电源', ('clock-controller', 'interconnect', 'rpmh', 'cmd-db', 'pdc')),
]


def main():
    tree = Tree(open(FDT, 'rb').read())
    print(f'# dagu 硬件清单（来源 `inputs/stock.fdt`，{len(tree.nodes)} 个节点）\n')
    print(show(tree.root))
    print()

    for title, needles in SECTIONS:
        rows = []
        for node in tree.nodes:
            if node is tree.root:
                continue
            text = node['name'] + ' ' + ' '.join(Tree.cstrs(node['props'].get('compatible', b'')))
            low = text.lower()
            if any(needle in low for needle in needles):
                rows.append(show(node))
        if rows:
            print(f'## {title}（{len(rows)}）\n')
            print('\n'.join(rows))
            print()

    print('## FDT 里出现的固件文件名\n')
    seen = set()
    for node in tree.nodes:
        for key, value in node['props'].items():
            for text in Tree.cstrs(value):
                if any(text.endswith(ext) for ext in ('.mbn', '.mdt', '.fw', '.bin', '.elf', '.jsn', '.b00')):
                    if text not in seen:
                        seen.add(text)
                        print(f'- `{text}`  ← `{node["path"]}` (`{key}`)')
    if not seen:
        print('- （FDT 未直接给出固件名）')
    return 0


if __name__ == '__main__':
    sys.exit(main())
