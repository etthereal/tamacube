# regenerate the translated firmware code (smart_tr_*.c, smart_tr_gen.inc) after changing the HLE addresses or the coverage; then check it with verify_replay.py (see ../README.md)
# --hot-nodes is what fits the linker's internal RAM segment (the board's smart_tr_chunk.h compiles this code for size: with shared memory-access calls, about 21 bytes per instruction). All of it must be in internal RAM (--hot-instr at least as large): translated code run from flash made the game slower, not faster (0.44x against 0.76x)
# cov_4, cov_5 are menu tours of a young pet (covmenu.py); cov_6, cov_7 tours with a grown pet, through Tama Work and the jobs (covreal.py), counted twice. Native routines (idle_hook) have their addresses zeroed in the coverage
cd ~/tama-smart/tools
python -c "import numpy as np; c = np.load('../../tools/smart/coverage.npz'); [np.save('../core/%s.npy' % k, c[k]) for k in c.files]"
python tr_gen.py ../rom/smart.bin ../core/cov_union.npy ../core/smart_tr_gen.inc --hot-nodes 7880 --hot-instr 100000 --chunk 1200 \
  --weights ../core/cov_1.npy,../core/cov_2.npy,../core/cov_3.npy,../core/cov_4.npy,../core/cov_5.npy,../core/cov_6.npy,../core/cov_7.npy,../core/cov_6.npy,../core/cov_7.npy
