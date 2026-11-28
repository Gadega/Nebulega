from pathlib import Path
import subprocess,os
r=Path('~/smg-ps3/nebula-ps3')
for name in ['check_submission.py','check_animation_cpu.py','check_material_merge.py','check_particle_reuse.py']:
 p=r/'tools'/name;s=p.read_text()
 # Use the same actual-source harness under memory/undefined-behavior instrumentation.
 s=s.replace("['clang',","['clang','-fsanitize=address,undefined','-fno-omit-frame-pointer',")
 s=s.replace("['clang++',","['clang++','-fsanitize=address,undefined','-fno-omit-frame-pointer',")
 out=r/'tools'/('.sanitized_'+name);out.write_text(s)
 try:subprocess.run(['python3',str(out)],check=True,cwd=r)
 finally:out.unlink()
print('Submission, animation/sort, grouping and particle reuse passed ASan + UBSan')
