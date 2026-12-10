#include "comparator_policies.h"

#include <utility>

#include <pagmo/r_policies/fair_replace.hpp>
#include <pagmo/s_policies/select_best.hpp>

namespace
{
    // Adds the given individuals of source, with their ids and fitness, to target
    void append(pagmo::individuals_group_t& target, const pagmo::individuals_group_t& source,
                const std::vector<size_t>& indexes)
    {
        for (const size_t i : indexes)
        {
            std::get<0>(target).push_back(std::get<0>(source)[i]);
            std::get<1>(target).push_back(std::get<1>(source)[i]);
            std::get<2>(target).push_back(std::get<2>(source)[i]);
        }
    }

    pagmo::individuals_group_t pick(const pagmo::individuals_group_t& group, const std::vector<size_t>& indexes)
    {
        pagmo::individuals_group_t picked;
        append(picked, group, indexes);
        return picked;
    }
}

comparator_select::comparator_select(fitness_comparator better) : _better(std::move(better))
{
}

pagmo::individuals_group_t comparator_select::select(const pagmo::individuals_group_t& inds,
                                                     const pagmo::vector_double::size_type& nx,
                                                     const pagmo::vector_double::size_type& nix,
                                                     const pagmo::vector_double::size_type& nobj,
                                                     const pagmo::vector_double::size_type& nec,
                                                     const pagmo::vector_double::size_type& nic,
                                                     const pagmo::vector_double& tol) const
{
    if (nec || nic)
    {
        return pagmo::select_best{}.select(inds, nx, nix, nobj, nec, nic, tol);
    }

    return pick(inds, rank_best(std::get<2>(inds), nobj, 1, _better));
}

std::string comparator_select::get_name() const
{
    return "Select best by comparator";
}

comparator_replace::comparator_replace(fitness_comparator better) : _better(std::move(better))
{
}

pagmo::individuals_group_t comparator_replace::replace(const pagmo::individuals_group_t& inds,
                                                       const pagmo::vector_double::size_type& nx,
                                                       const pagmo::vector_double::size_type& nix,
                                                       const pagmo::vector_double::size_type& nobj,
                                                       const pagmo::vector_double::size_type& nec,
                                                       const pagmo::vector_double::size_type& nic,
                                                       const pagmo::vector_double& tol,
                                                       const pagmo::individuals_group_t& mig) const
{
    if (nec || nic)
    {
        return pagmo::fair_replace{}.replace(inds, nx, nix, nobj, nec, nic, tol, mig);
    }

    // The island keeps its size: its individuals and the best migrant compete for its places
    auto merged = inds;
    append(merged, mig, rank_best(std::get<2>(mig), nobj, 1, _better));

    return pick(merged, rank_best(std::get<2>(merged), nobj, std::get<1>(inds).size(), _better));
}

std::string comparator_replace::get_name() const
{
    return "Replace worst by comparator";
}
