#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise the source-extracted shadow observer and current UTIL_EST."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile

here = Path(__file__).resolve().parent
root = here.parent
sched = root / "kernel/sched"


def function(source, signature):
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]


fair = (sched / "fair.c").read_text()
sched_h = (root / "include/linux/sched.h").read_text()
ems_h = (root / "include/linux/sched_ems.h").read_text()
history = ems_h[ems_h.index("struct ems_demand_history {"):].split("#endif", 1)[0]
estimate = sched_h[sched_h.index("struct util_est {"):].split("\n\n", 1)[0]

body = "\n".join((
    function((sched / "util_est.h").read_text(), "static inline unsigned int task_util_est_value("),
    function(fair, "static inline void ems_reset_demand_history("),
    function(fair, "static inline void ems_observe_demand("),
    function(fair, "static void util_est_reset(struct task_struct *p)\n{"),
    function(fair, "static struct util_est util_est_sample("),
    function(fair, "static void util_est_update(struct task_struct *p)"),
))

# Check production lifecycle and that only the trace reads the prediction.
fork = function(fair, "void init_entity_runnable_average(struct sched_entity *se)")
reset = function(fair, "static void util_est_reset(struct task_struct *p)\n{")
enqueue = function(fair, "enqueue_task_fair(struct rq *rq, struct task_struct *p, int flags)")
dequeue = function(fair, "static void dequeue_task_fair(struct rq *rq, struct task_struct *p, int flags)")
assert "ems_reset_demand_history(se);" in fork and "ems_reset_demand_history(se);" in reset
assert "if (task_wakeup)\n\t\tems_observe_demand(p, false);" in enqueue
assert "if (task_sleep) {\n\t\tems_observe_demand(p, true);" in dequeue
assert fair.count("ems_demand_predict(") == 1

source = (here / "cadenza-ems-demand-fixture.c.in").read_text()
source = source.replace("@HISTORY@", history).replace("@ESTIMATE@", estimate)
source = source.replace("@BODY@", body)
with tempfile.TemporaryDirectory(prefix="cadenza-ems-demand-") as tmp:
    path = Path(tmp) / "fixture.c"
    path.write_text(source)
    binary = path.with_suffix("")
    cc = shlex.split(os.environ.get("CC", "cc"))
    subprocess.run(
        cc + ["-std=gnu11", "-O1", "-g", "-fno-pie", "-no-pie",
              "-fno-omit-frame-pointer", "-fsanitize=address,undefined",
              "-fno-sanitize-recover=all", "-iquote", sched, path, "-o", binary],
        check=True,
    )
    subprocess.run([binary], check=True)
