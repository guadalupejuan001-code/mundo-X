import csv,statistics
for f in ['results','queries','scale']:
 data=list(csv.DictReader(open(f+'.csv')))
 for key in sorted(set((int(r['n']),r.get('mixed','0')) for r in data)):
  rows=[r for r in data if (int(r['n']),r.get('mixed','0'))==key]
  print(f,key,len(rows),*[round(statistics.median(float(r[k]) for r in rows),4) for k in data[0] if k not in ('n','seed','mixed') and rows[0][k]!='NA'])
