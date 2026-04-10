import struct
import sys

def parse_pcap(path):
    with open(path, 'rb') as f:
        data = f.read()
    magic = struct.unpack('<I', data[:4])[0]
    linktype = struct.unpack('<I', data[20:24])[0]
    print(f'Magic: {hex(magic)}, Linktype: {linktype}')
    offset = 24
    pkts = []
    while offset + 16 <= len(data):
        ts_sec, ts_usec, caplen, origlen = struct.unpack('<IIII', data[offset:offset+16])
        offset += 16
        pkt = data[offset:offset+caplen]
        offset += caplen
        pkts.append((ts_sec + ts_usec/1e6, pkt))
    return pkts, linktype

pkts, linktype = parse_pcap(sys.argv[1])
print(f'Total packets: {len(pkts)}')
print()

t0 = None
conns = {}
next_conn_id = 1
events = []

# Linktype 1=Ethernet (14 byte header), 101=Raw IP (no header)
if linktype == 1:
    ip_offset = 14
elif linktype == 101:
    ip_offset = 0
else:
    ip_offset = 0
    print(f'Unknown linktype {linktype}, assuming raw IP')

for i, (ts, pkt) in enumerate(pkts):
    if len(pkt) < ip_offset + 20: continue
    if linktype == 1:
        eth_type = struct.unpack('>H', pkt[12:14])[0]
        if eth_type != 0x0800: continue
    ip_start = ip_offset
    ihl = (pkt[ip_start] & 0x0F) * 4
    proto = pkt[ip_start + 9]
    if proto != 6: continue
    src_ip = '.'.join(str(b) for b in pkt[ip_start+12:ip_start+16])
    dst_ip = '.'.join(str(b) for b in pkt[ip_start+16:ip_start+20])
    tcp_start = ip_start + ihl
    src_port = struct.unpack('>H', pkt[tcp_start:tcp_start+2])[0]
    dst_port = struct.unpack('>H', pkt[tcp_start+2:tcp_start+4])[0]
    flags = pkt[tcp_start+13]
    data_off = (pkt[tcp_start+12] >> 4) * 4
    payload = pkt[tcp_start+data_off:]

    if src_port != 20320 and dst_port != 20320: continue

    if t0 is None: t0 = ts
    dt = ts - t0

    direction = 'TX' if dst_port == 20320 else 'RX'

    # Identify connection by phone-side port
    phone_port = src_port if direction == 'TX' else dst_port
    conn_key = phone_port
    if conn_key not in conns:
        conns[conn_key] = next_conn_id
        next_conn_id += 1
    conn_id = conns[conn_key]

    flag_str = ''
    if flags & 0x02: flag_str += 'S'
    if flags & 0x10: flag_str += 'A'
    if flags & 0x01: flag_str += 'F'
    if flags & 0x04: flag_str += 'R'
    if flags & 0x08: flag_str += 'P'

    events.append({
        'i': i, 'dt': dt, 'dir': direction, 'conn': conn_id,
        'flags': flag_str, 'payload': payload, 'phone_port': phone_port
    })

print(f'Connections: {conns}')
print()
print(f'{"#":>4} {"time":>8} {"dir":>3} {"conn":>4} {"flags":>5} {"len":>4}  hex')
print('-' * 120)

for e in events:
    p = e['payload']
    if len(p) == 0 and e['flags'] in ('S','SA','A','FA','F','R','RA'):
        print(f'{e["i"]:4d} {e["dt"]:8.3f} {e["dir"]:>3} c{e["conn"]:<3} {e["flags"]:>5} {len(p):4d}  [control]')
    elif len(p) > 0:
        hex_str = p.hex().upper()
        ascii_str = ''.join(chr(b) if 32 <= b < 127 else '.' for b in p)
        print(f'{e["i"]:4d} {e["dt"]:8.3f} {e["dir"]:>3} c{e["conn"]:<3} {e["flags"]:>5} {len(p):4d}  {hex_str[:100]}')
        if len(hex_str) > 100:
            print(f'{"":44}  {hex_str[100:200]}')
        print(f'{"":44}  ASCII: {ascii_str[:80]}')
