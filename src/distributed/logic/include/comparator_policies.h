#pragma once
#include <string>

#include <pagmo/types.hpp>

#include "fitness_order.h"

// Migration between nodes: picks a node's best individual to send to the other nodes,
// ranked by the solver setup's comparator, or default_better() without one
class comparator_select
{
    fitness_comparator _better;

public:
    comparator_select() = default;
    explicit comparator_select(fitness_comparator better);

    pagmo::individuals_group_t select(const pagmo::individuals_group_t& inds,
                                      const pagmo::vector_double::size_type& nx,
                                      const pagmo::vector_double::size_type& nix,
                                      const pagmo::vector_double::size_type& nobj,
                                      const pagmo::vector_double::size_type& nec,
                                      const pagmo::vector_double::size_type& nic,
                                      const pagmo::vector_double& tol) const;

    std::string get_name() const;
};

// Migration between nodes: an arriving individual replaces the node's worst one if it is better,
// by the same rule
class comparator_replace
{
    fitness_comparator _better;

public:
    comparator_replace() = default;
    explicit comparator_replace(fitness_comparator better);

    pagmo::individuals_group_t replace(const pagmo::individuals_group_t& inds,
                                       const pagmo::vector_double::size_type& nx,
                                       const pagmo::vector_double::size_type& nix,
                                       const pagmo::vector_double::size_type& nobj,
                                       const pagmo::vector_double::size_type& nec,
                                       const pagmo::vector_double::size_type& nic,
                                       const pagmo::vector_double& tol,
                                       const pagmo::individuals_group_t& mig) const;

    std::string get_name() const;
};
