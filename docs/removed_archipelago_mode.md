# Removed: the archipelago worker mode

The worker used to have two modes. `ARCHIPELAGO_BASED` was removed because the assignment asks
for one population per node, evaluated on all of the node's cores. It was introduced in
`adf964f`; the parent of the commit that added this document is the last one that contains it.

## What it did

A worker started with `--mode ARCHIPELAGO_BASED` did not evolve the population it received as one
population. Instead it:

1. Created one pagmo island per core (`std::thread::hardware_concurrency()`), capped by how many
   islands the received population could fill at `--min-pop-size` individuals (default 80).
2. Split the population among the islands. Each island got the same size, rounded down to a
   multiple of 4 and padded to the minimum; individuals left over went 4 at a time to the first
   islands, and missing ones were generated at random (each costing an evaluation).
3. Evolved the islands in a fully connected `pagmo::archipelago` for `island_cycle_count` cycles
   (a deployment option, default 1). Between cycles, pagmo's default policies moved one migrant
   per island (`select_best`, `fair_replace`).
4. Merged the islands and sent back the best `pop.size()` individuals, together with the
   algorithm of the first island, the number of islands and the number of individuals evolved.

The controller multiplied the unit's generations by `island_cycle_count` when it measured, planned
and calibrated the node.

## Why it was removed

- The assignment wants one population per node. The default mode (`SINGLE_THREADED`, now the only
  one) evolves the received population as a whole and spreads its fitness evaluations over the
  cores through `pagmo::bfe`; the SmartCGMS chain problem is safe to evaluate concurrently.
- Islands without enough individuals were padded with random ones, so a node did not evolve
  exactly the population it was assigned.
- Measured throughput per island fell as the number of islands grew, so splitting did not pay
  for itself on the tested nodes (Mac 8 cores, Raspberry Pi 4 cores).

## What was removed with it

- `worker_mode`, `_archipelago_based_worker`, `_compute_optimal_island_count`,
  `_split_population_for_islands` and the worker's minimum island size.
- The worker options `--mode` and `--min-pop-size` of `distributed-main-example`.
- The deployment option `island_cycle_count`, `work_container::cycleCount`, the cycle count of
  `distributed_island` and `island_assignment`, and the planner's multiplication by it.
- `select_best_N_into_new_population` and `build_new_population` from `population_tools.h`.
- `work_container::islandCount` and `work_container::evolvedPopulation`. The first let the
  controller tell throughput per island from that of the node; the second credited a node for the
  individuals its islands were padded with. Without islands the controller counts the returned
  population, as it did before either was added.

The cycle count of the controller's archipelago (`cycle_count`, migration between nodes) is a
different setting and remains.
