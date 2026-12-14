#pragma once

#include "resident_fifo_authority.hpp"

#include <memory>

namespace neura::nvm {
class Execution;

// Private diagnostic embedding. The VM remains the only heap and schedule
// owner. The only callback at the exact serial effect fence receives typed
// copied bits, cannot supply a value, and does not get a VM/backing pointer.
class ReferenceI32FieldAuthority {
public:
    struct Sites { std::uint32_t function, read_block, read_exit, write_block, write_exit; };
    struct Word {
        ResidentFifoSite site;
        std::uint32_t selected;
        std::uint64_t handle;
        std::uint32_t layout, old_bits, new_bits;
    };

    virtual ~ReferenceI32FieldAuthority() = default;
    virtual Sites sites() const noexcept = 0;
    virtual void attach(const nvr::Image&) = 0;
    virtual void read(const Word&) = 0;
    virtual void before_store(const Word&) = 0;
    virtual void after_store() noexcept = 0;
    virtual void reject() = 0;
    virtual void finish(std::optional<std::uint32_t> status) = 0;
    virtual void abandon() noexcept = 0;
    virtual bool failed() const noexcept = 0;

    static std::unique_ptr<Execution> start(const nvr::Image&, ReferenceI32FieldAuthority&);
};
} // namespace neura::nvm
