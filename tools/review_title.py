"""Owner-operated native Saturn review selector and per-item observations."""
import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import socket
import subprocess
import tkinter as tk
from tkinter import messagebox, ttk

def stamp(): return datetime.now(timezone.utc).isoformat(timespec='seconds')

class Review:
    def __init__(self,manifest):
        self.path=manifest.resolve()
        self.data=json.loads(self.path.read_text(encoding='utf-8'))
        self.root=self.path.parent
        self.exe=Path(self.data['exe'])
        self.build=hashlib.sha256(self.exe.read_bytes()).hexdigest()
        if self.build!=self.data['binary_sha256']: raise ValueError('The review program changed; prepare the current build first')
        self.profile=self.root/'profile'
        self.profile.mkdir(exist_ok=True)
        self.observations=self.root/'observations.json'
        self.results=json.loads(self.observations.read_text()) if self.observations.exists() else {}
        self.process=None;self.log=None;self.port=None
        self.window=tk.Tk();self.window.title(self.data['title']+' review')
        self.window.geometry('760x560')
        self.selected=tk.StringVar(value=self.data['cases'][0]['name'])
        self.status=tk.StringVar(value='Choose a check, then Play. The first game launch is yours.')
        body=ttk.Frame(self.window,padding=16);body.pack(fill='both',expand=True)
        ttk.Label(body,text=self.data['title']+' — review',font=('Segoe UI',16)).pack(anchor='w')
        choices=ttk.Combobox(body,textvariable=self.selected,state='readonly',values=[c['name'] for c in self.data['cases']])
        choices.pack(fill='x',pady=12);choices.bind('<<ComboboxSelected>>',lambda event:self.show_case())
        self.steps=tk.Text(body,height=9,wrap='word',font=('Segoe UI',11));self.steps.pack(fill='x')
        controls=ttk.Frame(body);controls.pack(fill='x',pady=10)
        for label,callback in [('Play / Resume',self.play),('Pause',lambda:self.action('pause')),
                               ('Restart',self.restart),('Capture',self.capture)]:
            ttk.Button(controls,text=label,command=callback).pack(side='left',padx=(0,8))
        ttk.Label(body,textvariable=self.status,wraplength=710).pack(anchor='w',pady=(0,8))
        ttk.Label(body,text='Your notes').pack(anchor='w')
        self.notes=tk.Text(body,height=5,wrap='word',font=('Segoe UI',10));self.notes.pack(fill='both',expand=True)
        results=ttk.Frame(body);results.pack(fill='x',pady=(10,0))
        for label in ('Pass','Bug found','Deferred'):
            ttk.Button(results,text=label,command=lambda value=label:self.record(value)).pack(side='left',padx=(0,8))
        self.window.protocol('WM_DELETE_WINDOW',self.close_panel)
        self.show_case()

    def case(self): return next(c for c in self.data['cases'] if c['name']==self.selected.get())

    def show_case(self):
        case=self.case()
        self.steps.configure(state='normal');self.steps.delete('1.0','end')
        self.steps.insert('1.0',case['steps']+'\n\nExpected: '+case['expected'])
        self.steps.configure(state='disabled');self.notes.delete('1.0','end')
        prior=self.results.get(case['id'],[])
        if prior:
            self.notes.insert('1.0',prior[-1].get('notes',''))
            self.status.set('Last observation: '+prior[-1]['result']+' — '+prior[-1]['at'])

    def command(self,text):
        with socket.create_connection(('127.0.0.1',self.port),timeout=2) as connection:
            connection.settimeout(2);connection.sendall(text.encode('utf-8')+b'\n')
            with connection.makefile('r',encoding='utf-8') as stream:
                response=json.loads(stream.readline())
                if 'connected' in response: response=json.loads(stream.readline())
        if response.get('ok') is False: raise RuntimeError(response.get('error','The game refused this command'))
        return response

    def owned_runtime(self):
        response=self.command('status')
        if not self.process or response.get('pid')!=self.process.pid:
            raise RuntimeError('This connection belongs to another program')
        return response

    def start(self):
        if hashlib.sha256(self.exe.read_bytes()).hexdigest()!=self.build:
            raise RuntimeError('The review build changed')
        with socket.socket() as listener:
            listener.bind(('127.0.0.1',0));self.port=listener.getsockname()[1]
        environment=dict(os.environ,SATURNLLR_REVIEW_PORT=str(self.port))
        environment.pop('SATURNLLR_REVIEW_REPLAY',None)
        self.log=(self.root/'game.log').open('a',encoding='utf-8')
        self.process=subprocess.Popen([str(self.exe),'--launcher','--bios',self.data['bios'],
                                       '--disc',self.data['disc'],'--profile-dir',str(self.profile)],
                                      cwd=self.exe.parent,env=environment,stdout=self.log,stderr=subprocess.STDOUT,
                                      creationflags=subprocess.CREATE_NO_WINDOW if os.name=='nt' else 0)
        self.status.set('The launcher is open with inputs filled in. Click its Play button; the game starts paused. Then use Play / Resume here.')

    def play(self):
        try:
            if self.process is None or self.process.poll() is not None: self.start()
            else:
                self.owned_runtime();self.command('resume');self.status.set('Playing — use Pause whenever you need it.')
        except (OSError,ValueError,RuntimeError) as error:
            self.status.set('If the launcher is still open, click its Play button first. '+str(error))

    def action(self,text):
        try:
            self.owned_runtime();self.command(text);self.status.set('Paused.' if text=='pause' else 'Playing.')
        except (OSError,ValueError,RuntimeError) as error: self.status.set(str(error))

    def restart(self):
        if self.process and self.process.poll() is None:
            try:
                self.owned_runtime();self.command('quit')
            except (OSError,ValueError,RuntimeError):
                self.status.set('Close this check’s launcher, then press Restart.');return
            self.status.set('Closing this game before restarting…')
            self.window.after(150,self.finish_restart)
        else: self.start()

    def finish_restart(self):
        if self.process and self.process.poll() is None:
            self.window.after(150,self.finish_restart);return
        if self.log:self.log.close();self.log=None
        self.start()

    def capture(self):
        try:
            self.owned_runtime()
            folder=self.root/'captures';folder.mkdir(exist_ok=True)
            path=folder/(self.case()['id']+'-'+datetime.now().strftime('%Y%m%d-%H%M%S')+'.ppm')
            self.command('capture '+str(path));self.status.set('Capture saved for this check.')
        except (OSError,ValueError,RuntimeError) as error:self.status.set(str(error))

    def record(self,result):
        self.results.setdefault(self.case()['id'],[]).append({'at':stamp(),'result':result,
            'notes':self.notes.get('1.0','end').strip(),'binary_sha256':self.build})
        pending=self.observations.with_suffix('.pending')
        pending.write_text(json.dumps(self.results,indent=2)+'\n',encoding='utf-8')
        pending.replace(self.observations)
        self.status.set('Saved '+result+' for '+self.case()['name']+'.')

    def close_panel(self):
        # Closing the selector never closes or relaunches an owner's game.
        if self.log:self.log.close()
        self.window.destroy()

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--manifest',type=Path,required=True)
    args=p.parse_args()
    review=Review(args.manifest);review.window.mainloop()

if __name__=='__main__': main()
