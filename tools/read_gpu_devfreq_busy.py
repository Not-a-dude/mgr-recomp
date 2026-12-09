#!/usr/bin/env python3
"""Observe existing devfreq monitor events via temporary perf FDs.

Requires existing root/perf access. Does not write tracefs, alter polling,
governors, GPU priority/frequency, or stop the game. Only GPU records retained.
"""
import collections,ctypes,fcntl,json,mmap,os,re,struct,time
from pathlib import Path
from native_game_cpu_sample import Atomic,PerfAttr,ring_bytes

def main():
    assert os.uname().machine=='aarch64'
    os.sched_setaffinity(0,{0,1});os.nice(15)
    event=Path('/sys/kernel/tracing/events/devfreq/devfreq_monitor')
    fmt=(event/'format').read_text();event_id=int((event/'id').read_text())
    fields={}
    for line in fmt.splitlines():
        m=re.search(r'field:.*\b(\w+);\s*offset:(\d+);\s*size:(\d+);',line)
        if m:fields[m[1]]=(int(m[2]),int(m[3]))
    assert all(fields[k][1]==8 for k in ['freq','busy_time','total_time'])
    assert fields['dev_name'][1]==4
    def parse(raw):
        off,size=fields['dev_name'];loc=struct.unpack_from('<I',raw,off)[0]
        pos,length=loc&65535,loc>>16
        if pos+length>len(raw):raise ValueError('Name outside trace record')
        name=raw[pos:pos+length].rstrip(b'\0').decode()
        if name!='5000000.gpu':return None
        return dict(device=name,**{k:struct.unpack_from('<Q',raw,fields[k][0])[0]for k in ['freq','busy_time','total_time']})
    # Validate the raw field decoder with an invented record before opening FDs.
    test=bytearray(96);name=b'5000000.gpu\0';test[64:64+len(name)]=name
    struct.pack_into('<I',test,fields['dev_name'][0],64|(len(name)<<16))
    for k,v in [('freq',750000000),('busy_time',250),('total_time',1000)]:struct.pack_into('<Q',test,fields[k][0],v)
    assert parse(test)['busy_time']==250
    libc=ctypes.CDLL(None,use_errno=True);libc.syscall.restype=ctypes.c_long
    atomic=Atomic();page=os.sysconf('SC_PAGESIZE');rings=[];records=[];stats=collections.Counter()
    started=time.monotonic();cpu_started=time.process_time()
    try:
        for cpu in range(os.cpu_count()):
            attr=PerfAttr();attr.type=2;attr.size=ctypes.sizeof(attr);attr.config=event_id
            attr.sample_freq=1;attr.sample_type=(1<<2)|(1<<10);attr.flags=1;attr.wakeup_events=1
            fd=libc.syscall(241,ctypes.byref(attr),-1,cpu,-1,8)
            if fd<0:raise OSError(ctypes.get_errno(),os.strerror(ctypes.get_errno()))
            buf=mmap.mmap(fd,2*page,flags=mmap.MAP_SHARED,prot=mmap.PROT_READ|mmap.PROT_WRITE)
            address=ctypes.addressof(ctypes.c_char.from_buffer(buf))
            offset=struct.unpack_from('<Q',buf,1040)[0]or page;size=struct.unpack_from('<Q',buf,1048)[0]or page
            assert offset+size<=len(buf)and not size&(size-1)
            rings.append(dict(fd=fd,buffer=buf,address=address,offset=offset,size=size,tail=atomic.acquire(address+1032)))
        for r in rings:fcntl.ioctl(r['fd'],0x2400,0)
        started=time.monotonic();deadline=started+10
        def drain():
            for r in rings:
                head=atomic.acquire(r['address']+1024);available=head-r['tail']
                if not 0<=available<=r['size']:raise RuntimeError('Perf ring overrun')
                data=ring_bytes(r['buffer'],r['offset'],r['size'],r['tail'],available);cursor=0
                while cursor<len(data):
                    typ,misc,length=struct.unpack_from('<IHH',data,cursor)
                    assert 8<=length<=len(data)-cursor
                    body=data[cursor+8:cursor+length]
                    if typ==9:
                        timestamp,raw_size=struct.unpack_from('<QI',body)
                        assert raw_size<=len(body)-12
                        row=parse(body[12:12+raw_size])
                        if row is not None:row['timestamp_ns']=timestamp;records.append(row)
                    elif typ==2:stats['lost']+=struct.unpack_from('<QQ',body)[1]
                    else:stats['record_type_'+str(typ)]+=1
                    cursor+=length
                r['tail']=head;atomic.release(r['address']+1032,head)
        while time.monotonic()<deadline:drain();time.sleep(.025)
        for r in rings:fcntl.ioctl(r['fd'],0x2401,0)
        drain()
    finally:
        for r in rings:
            fcntl.ioctl(r['fd'],0x2401,0);r['buffer'].close();os.close(r['fd'])
    assert records and not stats['lost']
    total=sum(r['total_time']for r in records);busy=sum(r['busy_time']for r in records)
    # The independent wall/XO reads can straddle slightly different instants.
    # Preserve overshoots instead of discarding raw evidence or hiding them.
    overshoots=[r for r in records if r['busy_time']>r['total_time']]
    print(json.dumps(dict(source='Existing msm devfreq GPU busy callback/GMU power counter; perf tracepoint devfreq_monitor',event_id=event_id,seconds=time.monotonic()-started,own_cpu_seconds=time.process_time()-cpu_started,hardware_busy_percent_raw=100*busy/total,busy_us=busy,total_us=total,above_total_records=len(overshoots),max_overshoot_us=max((r['busy_time']-r['total_time']for r in overshoots),default=0),records=records,perf_stats=dict(stats),format=fmt,settings_changed=False)))

if __name__=='__main__':main()
