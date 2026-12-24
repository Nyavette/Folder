from pathlib import Path
import win32gui as g,win32process as wp,psutil,os,time,struct,ctypes,subprocess,json
ctypes.windll.user32.SetProcessDPIAware()
os.chdir(Path(__file__).resolve().parents[2])
exe=Path('bin/fm.exe').resolve()
state=Path(os.environ['LOCALAPPDATA'])/'Folder/fm-state.txt'
def verify(p):
 b=p.read_bytes();a=Path('app/assets/fm.ico').read_bytes()
 for i in range(10):
  n,k=struct.unpack_from('<II',a,14+16*i)
  assert a[k:k+n] in b
 print(p,'10 icons verified',flush=True)
def windows():
 r=[]
 def cb(h,_):
  if g.GetClassName(h)!='FolderFm':return
  pid=wp.GetWindowThreadProcessId(h)[1]
  if Path(psutil.Process(pid).exe())==exe:r.append([pid,h,g.GetWindowText(h),g.GetWindowRect(h),g.IsWindowVisible(h),g.GetWindowPlacement(h)])
 g.EnumWindows(cb,None)
 return r
def snap(h,name):
 g.SendMessage(h,16,0,0)
 b=state.read_bytes();Path('obj/'+name+'.txt').write_bytes(b)
 lines=b.decode('utf-8-sig').splitlines()
 return (lines[0],[s.split('\t')[0] for s in lines[1:] if s])
if __name__=='__main__':
 verify(Path('bin/dev/fm.exe'))
 old,=windows();print(old,flush=True)
 Path('obj/oldwindow.json').write_text(json.dumps(old))
 before=snap(old[1],'before')
 print('tabs',len(before[1]),before[0],flush=True)
 stamp=exe.stat().st_mtime_ns
 try:subprocess.run(['cmd','/c',r'app\scripts\build.bat','fm'],check=True)
 except:
  if old[4]:g.SendMessage(old[1],273,100,0)
  raise
 assert exe.stat().st_mtime_ns>stamp
 verify(exe)
 for j in range(120):
  time.sleep(1)
  if not psutil.pid_exists(old[0]) and len(windows())==1:break
 time.sleep(2)
 new,=windows();h=new[1]
 after=snap(h,'after')
 if old[4]:
  g.SendMessage(h,273,100,0)
  if old[5][1] in (2,3):g.ShowWindow(h,old[5][1])
 time.sleep(.5)
 final,=windows();print(final, 'tabs',len(after[1]),'active',after[0],'match',before==after,'old exited',not psutil.pid_exists(old[0]),psutil.Process(final[0]).cmdline())
 assert before==after and not psutil.pid_exists(old[0]) and final[4]==old[4]
