#pragma once

/*
 * Measurements of HandleGC in the kernel: the port of "HandleGC.Stress --measure" and of the access benchmark of the
 * prototype. Built with -DPLURALITY_MEASURE ("make measure"): after the self-tests the kernel runs them and prints
 * Markdown tables between "=== measure begin" and "=== measure end". All arithmetic is integer: no FPU in the kernel.
 * PLURALITY_MEASURE_STEP_MS sets the length of one step (default 2000 ms)
 */
void measure_all(void);
