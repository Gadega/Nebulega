from pathlib import Path
import subprocess,hashlib,datetime,json,os,time
r=Path.home()/'smg-ps3/nebula-ps3';os.chdir(r)
tests=['check_animation_alignment.py','check_async_animation.py','check_draw_merge.py','check_lookahead.py','check_gpu_upload_words.py','check_vertex_plans.py','check_renderer_round2.py','check_recovered_shaders.py','check_vmx_powerpc.py','check_vmx_trig.py','check_vmx_trig_powerpc.py','check_spu_vector.py','check_expanded_workers.py','check_cpu_redesign.py','check_pose_material.py','check_pose_capture.py','check_color_divide.py','check_animation_cpu.py','check_material_merge.py','check_form_pipeline.py','check_registry_warm.py','check_particle_preparation.py','check_particle_kernel.py','check_particle_reuse.py','check_pointer_particles.py','check_material_fixes.py','check_submission.py','check_water_fps.py','check_hybrid_cache.py','check_palette_core.py','check_lazy_shader_bind.py','check_shutdown.py','check_sound_io.py','check_ppu_clock.py']
env=os.environ.copy();env['UBSAN_OPTIONS']='halt_on_error=1'
sha=lambda p:hashlib.sha256(p.read_bytes()).hexdigest()
binary=r/'build-ps3/EBOOT.BIN';binary_hash=sha(binary)
report={'started_utc':datetime.datetime.now(datetime.timezone.utc).isoformat(),'binary_sha256':binary_hash,'binary_bytes':binary.stat().st_size,'tests':[]}
log=r/'build-ps3/release-validation.log'
with log.open('w') as output:
 for test in tests:
  output.write('\nTEST '+test+'\n');output.flush();start=time.monotonic()
  result=subprocess.run(['python3',str(r/'tools'/test)],env=env,stdout=output,stderr=subprocess.STDOUT)
  entry={'test':test,'exit_code':result.returncode,'seconds':round(time.monotonic()-start,3)};report['tests'].append(entry)
  print(('PASS ' if result.returncode==0 else 'FAIL ')+test,flush=True)
  if result.returncode:
   (r/'build-ps3/release-validation.json').write_text(json.dumps(report,indent=2));raise SystemExit(result.returncode)
 subprocess.run(['git','diff','--check'],stdout=output,stderr=subprocess.STDOUT,check=True)
 symbols=subprocess.check_output(['/usr/local/ps3dev/ppu/bin/ppu-nm','-u','build-ps3/render_rsx.o'],text=True)
 forbidden={'rsxSetTransferData','rsxSetTimeStamp','gcmGetTimeStamp','gcmGetTimeStampLocation'}
 assert not any(line.split()[-1] in forbidden for line in symbols.splitlines() if line.split())
 size=subprocess.check_output(['/usr/local/ps3dev/spu/bin/spu-size','build-ps3/spu/worker_spu.elf'],text=True)
 columns=size.splitlines()[1].split();spu_bytes=sum(map(int,columns[:3]));assert spu_bytes<192*1024
 assert 'objects: 1609 / 1609, failed: 0' in Path('/tmp/smg-vmx-trig-game-build.log').read_text()
 assert (r/'build-ps3-cpu/fails.txt').stat().st_size==0
 assert len(list((r/'build-ps3-cpu/obj').glob('*.o')))==1609
 assert sha(binary)==binary_hash,'binary changed during validation'
 report.update({'finished_utc':datetime.datetime.now(datetime.timezone.utc).isoformat(),'all_passed':True,'spu_static_bytes':spu_bytes,'backend_forbidden_symbols_absent':True,'full_game_objects':1609,'math_header_sha256':sha(r.parent/'ref/nebula/native/math/include/nebula_math.h')})
(r/'build-ps3/release-validation.json').write_text(json.dumps(report,indent=2)+'\n')
print('RELEASE VERIFIED '+binary_hash+' bytes '+str(binary.stat().st_size),flush=True)
