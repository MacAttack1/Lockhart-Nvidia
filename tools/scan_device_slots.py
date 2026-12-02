# Lists the ID3D12Device vtable slots the game calls through its device globals.
# Usage: python tools/scan_device_slots.py <game exe> 0x148759d00 0x1475df040 0x1475df048 0x1475df050
import sys,struct,re,collections
sys.path.insert(0,__import__('os').path.dirname(__file__))
from pelib import PE
pe=PE(sys.argv[1]); b=pe.b; base=pe.image_base
text=next(s for s in pe.sections if s['name']=='.text'); t0=text['va']; tb=b[text['rawptr']:text['rawptr']+text['rawsize']]
globs=[int(x,16)-base for x in sys.argv[2:]]
loads=[]
for m in re.finditer(rb'[\x48\x4c]\x8b[\x05\x0d\x15\x1d\x25\x2d\x35\x3d]',tb):
    i=m.start()
    if t0+i+7+struct.unpack_from('<i',tb,i+3)[0] in globs: loads.append(i)
slots=collections.defaultdict(list)
for i in loads:
    w=tb[i+7:i+90]
    # first indirect call through a register+disp: FF 90/91/92/93/96/97 disp32 or FF 50.. disp8
    for j in range(len(w)-6):
        if w[j]==0xff and w[j+1] in (0x90,0x91,0x92,0x93,0x96,0x97):
            d=struct.unpack_from('<i',w,j+2)[0]; slots[d//8].append(base+t0+i+7+j); break
        if w[j]==0xff and w[j+1] in (0x50,0x51,0x52,0x53,0x56,0x57):
            d=w[j+2]; slots[d//8].append(base+t0+i+7+j); break
        if w[j]==0xff and w[j+1]==0x15: break  # direct call - stop
for k in sorted(slots): print(k, len(slots[k]), ' '.join(hex(x) for x in slots[k][:3]))
