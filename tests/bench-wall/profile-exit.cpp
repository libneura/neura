// Linked only into the instrumented executables by profile-runtime.py.
// The server deliberately calls _Exit after draining requests. Flush
// GCC's counters there without changing the server's shutdown protocol.
extern "C" void __gcov_dump();
extern "C" [[noreturn]] void __real__Exit(int status);

extern "C" [[noreturn]] void __wrap__Exit(int status) {
    __gcov_dump();
    __real__Exit(status);
}
