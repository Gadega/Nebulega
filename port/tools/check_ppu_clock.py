from pathlib import Path
import subprocess, shutil, hashlib, random
r=Path('~/smg-ps3/nebula-ps3');w=Path('/mnt/c/Users/<user>/Desktop/Mario galaxy ps3')
# Exercise the exact fixed-point conversion used by the PPU clock.
rng=random.Random(147)
for frequency in [1,1000000,79800000,80000000,100000000,1000000000,10000000000]:
 scale=(1000000000<<32)//frequency
 last=-1
 for ticks in sorted([0,1,frequency]+[rng.randrange(frequency*86400*30) for _ in range(20000)]):
  actual=(ticks*scale)>>32;exact=ticks*1000000000//frequency
  assert actual>=last and 0<=exact-actual<=(ticks>>32)+1
  last=actual
print('Clock: 140021 monotonic conversion cases, runtime-frequency and 30-day error bounds passed')
