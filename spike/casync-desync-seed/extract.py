import sys
def elements(b):
    i=0; out=[]
    while i<len(b):
        t=b[i]; i+=1
        if t==0x01:
            s=bytearray()
            while True:
                c=b[i]; i+=1
                if c==0:
                    if i<len(b) and b[i]==0xff: s.append(0); i+=1
                    else: break
                else: s.append(c)
            out.append(bytes(s))
        elif 0x0c<=t<=0x1c:
            n=t-0x14
            if n>=0: v=int.from_bytes(b[i:i+n],'big') if n else 0; i+=n
            else: n=-n; v=int.from_bytes(b[i:i+n],'big')-(1<<(8*n))+1; i+=n
            out.append(v)
        else: raise Exception(hex(t))
    return out
for group,name in (("the large blob: chunk","large.bin"),("the same content chunked by desync's rule: chunk","prefix.bin")):
    data=bytearray()
    for line in open('corpus.txt'):
        f=line.rstrip('\n').split('\t')
        if f[0]=='write' and f[-1].startswith(group):
            data+=elements(bytes.fromhex(f[2]))[-1]
    open(name,'wb').write(data); print(name,len(data))
