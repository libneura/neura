# grpc-go interop

`run.py` runs grpc-go 1.84's interop cases against `Std.Net.Rpc` in both directions, over loopback:

- grpc-go's own interop client cases, through `google.golang.org/grpc/interop`'s `Do*` functions in [`tclient/main.go`](tclient/main.go), against the `grpc.testing.TestService` that [`testservice.nra`](testservice.nra) serves with `Std.Net.Rpc.GrpcServer`. Three more cases need the server side: health `Check`, health `Watch` (UNIMPLEMENTED in this release) and reflection's `list_services`.
- `testservice.nra`'s client, one case at a time, against grpc-go's official interop server, `google.golang.org/grpc/interop/server`.

The cases are `empty_unary`, `large_unary`, `client_streaming`, `server_streaming`, `ping_pong`, `empty_stream`, `custom_metadata`, `status_code_and_message`, `special_status_message`, `unimplemented_method`, `unimplemented_service`, `cancel_after_begin`, `cancel_after_first_response` and `timeout_on_sleeping_server`, as grpc's interop test descriptions define them.

**It never downloads.** The Go programs build only from the module cache, with `GOPROXY=off`, `GOFLAGS=-mod=readonly` and `GOTOOLCHAIN=local`. `run.py` uses the first Go toolchain at least as new as [`go.mod`](go.mod) asks for. It looks at `--go`, then `go` on the path, then a toolchain the module cache already holds. Without one, or without the modules in the cache, it exits with 77, which CTest reports as skipped.

**CI has no Go,** and Tier 1 fails on a skipped test, so the CTest entry `stdlib-net-rpc-grpc-go-interop` exists only when you configure with `-DNEURA_TEST_GRPC_GO=ON`. It is local evidence. Run it through CTest that way, or directly with:

```sh
python3 tests/interop/grpc-go/run.py --neura build/neura --work build/grpc-go-interop
```
