#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <system_error>
#include <thread>
#include <vector>

namespace mx::parallel {
inline unsigned capacity(unsigned jobs, std::size_t count) {
    return unsigned(std::min<std::size_t>(count,std::max(1u,std::min(32u,jobs))));
}

// Assign each worker a first region, then share remaining work dynamically.
// Each region owns its result. Report errors in source order, never race order.
template<class F> unsigned each(std::size_t count, unsigned jobs, F fn) {
    const auto n=capacity(jobs,count);
    if(n<2){
        for(std::size_t i=0;i<count;++i)fn(i);
        return n;
    }
    std::vector<std::exception_ptr> errors(count);
    std::vector<std::thread> team;
    team.reserve(n-1);
    std::atomic<std::size_t> next{n};
    auto worker=[&](std::size_t i){
        for(;i<count;i=next.fetch_add(1,std::memory_order_relaxed)){
            try { fn(i); } catch(...) { errors[i]=std::current_exception(); }
        }
    };
    unsigned started=1;
    try {
        for(;started<n;++started)team.emplace_back(worker,started);
    }catch(const std::system_error&){
        // If the OS limits threads, the caller takes the unassigned slots.
        for(unsigned i=started;i<n;++i)worker(i);
    }
    worker(0);
    for(auto& w:team)w.join();
    for(auto& e:errors)if(e)std::rethrow_exception(e);
    return started;
}
} // namespace mx::parallel
