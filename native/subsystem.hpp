#ifndef ZYGISK_THROTTLER_SUBSYSTEM_HPP
#define ZYGISK_THROTTLER_SUBSYSTEM_HPP

#include "types.hpp"

namespace throttler {

class IAppSubsystem {
public:
    virtual ~IAppSubsystem() = default;
    virtual const char *name() const = 0;
    virtual bool init(const AppConfig &config) = 0;
    virtual void post_specialize() = 0;
    virtual void shutdown() = 0;
};

class IRootSubsystem {
public:
    virtual ~IRootSubsystem() = default;
    virtual const char *name() const = 0;
    virtual bool init() = 0;
    virtual bool apply_to_process(int pid, const AppConfig &config) = 0;
};

} // namespace throttler

#endif
