interrupt
set pagination off
# Ares' GDB stub accepts classic hex memory writes but logs binary X packets
# as Unknown-Command. Keep the table loader compatible with that stub.
set remote binary-download off
python
import gdb
import re

events = []
for line in open('/Users/cdb/Projects/n64/fake-08/platform/n64/replays/ld45-heavy.replay'):
    line = line.split('#', 1)[0].strip()
    fields = line.split()
    if len(fields) < 2 or fields[0] != 'at':
        continue
    frame = int(fields[1], 0)
    if fields[2] == 'raw':
        raw = int(fields[3], 0)
        sx = sy = 0
    elif fields[2] == 'input':
        raw = int(fields[3], 0)
        sx = int(fields[4], 0)
        sy = int(fields[5], 0)
    else:
        continue
    packed = (raw & 0xffff) | ((sx & 0xff) << 16) | ((sy & 0xff) << 24)
    events.append((frame, packed))

if len(events) > 1024:
    raise gdb.GdbError('replay table is too large')
for i, (frame, packed) in enumerate(events):
    gdb.execute('set var g_n64_replay_table[%d].frame = %d' % (i, frame), to_string=True)
    gdb.execute('set var g_n64_replay_table[%d].input = %d' % (i, packed), to_string=True)
gdb.execute('set var g_n64_replay_table_count = %d' % len(events), to_string=True)
print('[replay-table] loaded %d events' % len(events))
end
detach
