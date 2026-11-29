#!/usr/bin/env python3
"""Dump the SPIR-V interface of the c0-images probe: images (dim/format/sampled),
bindings, sets, entry point."""
import os
import struct

d = open(os.path.expanduser('~/ps5hb-vk120/probes/c0-images/dispatch.spv'), 'rb').read()
w = [int.from_bytes(d[i:i+4], 'little') for i in range(0, len(d), 4)]
DIM = {0:'1D',1:'2D',2:'3D',3:'Cube',4:'Rect',5:'Buffer',6:'SubpassData'}

i = 5
types = {}
while i < len(w):
    op = w[i] & 0xffff
    wc = w[i] >> 16
    if wc == 0:
        break
    if op == 23:  # OpTypeVoid etc - not needed
        pass
    if op == 32:  # OpTypeFunction (skip)
        pass
    if op == 71:  # OpTypeImage
        r = w[i+1]
        types[r] = ('image', DIM.get(w[i+3], w[i+3]), w[i+8], w[i+7])
        print(f'OpTypeImage id={r} dim={DIM.get(w[i+3], w[i+3])} sampled={w[i+7]} format={w[i+8]}')
    if op == 72:
        r = w[i+1]
        types[r] = ('sampler',)
        print(f'OpTypeSampler id={r}')
    if op == 33:
        print(f'OpTypeSampledImage id={w[i+1]} of image id={w[i+2]}')
    i += wc

i = 5
deco = {}
while i < len(w):
    op = w[i] & 0xffff
    wc = w[i] >> 16
    if wc == 0:
        break
    if op == 21:  # OpDecorate
        tgt, dec = w[i+1], w[i+2]
        if dec == 2:
            deco.setdefault(tgt, {})['binding'] = w[i+3]
        if dec == 3:
            deco.setdefault(tgt, {})['set'] = w[i+3]
        if dec == 11:  # DescriptorSet? no, 11 is DescriptorSet... actually 3 is Set
            pass
    i += wc

i = 5
while i < len(w):
    op = w[i] & 0xffff
    wc = w[i] >> 16
    if wc == 0:
        break
    if op == 59:  # OpVariable: result id, storage class
        r = w[i+1]
        sc = w[i+2]
        d0 = deco.get(r, {})
        if sc == 12:  # UniformConstant
            print(f'OpVariable id={r} UniformConstant binding={d0.get("binding")} set={d0.get("set")}')
    if op == 15:  # OpEntryPoint
        print(f'OpEntryPoint model={w[i+1]} name={w[i+2]}')
    i += wc
