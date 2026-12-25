import sys,os,json,re,threading,subprocess,tempfile,hashlib,time,struct,math,queue
print(sys.version.split()[0],sys.platform,os.getcwd(),os.cpu_count())
print(json.dumps({"a":[1,2.5,None]}),re.sub(r'(\w+)','<\\1>','ab cd'),math.sqrt(2))
q=queue.Queue(); ts=[threading.Thread(target=lambda i=i:q.put(i*i)) for i in range(5)]
[t.start() for t in ts]; [t.join() for t in ts]; print(sorted(q.get() for _ in range(5)))
print(subprocess.run(['cmd','/c','echo','child'],capture_output=True,text=True).stdout.strip())
print(subprocess.check_output([sys.executable,'-c','print(6*7)']).decode().strip())
with tempfile.TemporaryDirectory() as d:
    p=os.path.join(d,'x.txt'); open(p,'w').write('zeile\n'*3); print(len(open(p).readlines()),os.listdir(d))
print(hashlib.md5(b'abc').hexdigest(),time.strftime('%Y')>'2000')
import socket; a,b=socket.socketpair(); a.sendall(b'hi'); print(b.recv(9)); a.close(); b.close()
import asyncio
async def m():
    s=await asyncio.start_server(lambda r,w:(w.write(b'yo'),w.close()),'127.0.0.1',0)
    r,w=await asyncio.open_connection(*s.sockets[0].getsockname()); print(await r.read()); s.close()
asyncio.run(m())
try: 1/0
except ZeroDivisionError as e: print('caught',e)
