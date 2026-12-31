"""Alterna el orden. Cada fila contiene cinco tiempos en ns por vuelta."""
import os
import statistics as st
import subprocess
import sys

binary = sys.argv[1]
def ejecutar(mode, *args, **kw):
    env = dict(os.environ, **kw)
    env.pop('MODO_MX', None)
    if mode == 'mx':
        env['MODO_MX'] = '1'
    p = subprocess.run([binary,*args], env=env, capture_output=True, text=True)
    if p.returncode:
        print(p.stdout[-2000:], p.stderr[-2000:])
        p.check_returncode()
    return p.stdout, p.stderr

forms = ['load16','store16','load32','store32','load64','store64']
times = {k:{f:[] for f in forms} for k in ['base','mx']}
for mode in times:
    data, trace = ejecutar(mode, '--seed','42', PRUEBA_CADENAS='1')
    print('CONTROL', mode, data.strip()[-220:])
    if 'malos=0' not in data:
        raise RuntimeError('contraste con la referencia fallido')
for n in range(6):
    for mode in (['base','mx'] if n%2==0 else ['mx','base']):
        data, trace = ejecutar(mode, '--bench','200000',BANCO_CADENAS='1')
        if not n:
            print(trace.strip()[-600:])
        for f in forms:
            marker = f'EMIT mode={mode} width={f[-2:]} store={int(f.startswith("store"))}'
            if marker not in trace:
                raise ValueError('Falta ejecución del emisor '+marker+' '+trace[-400:])
            values = [float(line.split()[2]) for line in data.splitlines() if line.startswith('TIME '+f+' ')]
            if len(values)!=5 or min(values)<=0:
                raise RuntimeError(data[-1200:])
            print('RAW',n,mode,f,*values,flush=True)
            times[mode][f].extend(values)
for f in forms:
    a,b = [st.median(t[f]) for t in times.values()]
    print(f'RESULT {f} base_ns={a:.5f} mx_ns={b:.5f} ns_change_pct={100*(b/a-1):+.2f} n=30')
