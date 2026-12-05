# Cap'n Proto 1.5.0 test messages: provenance

These three files are Cap'n Proto's own test messages, kept as they are under the MIT licence in `LICENSE` beside them. `programs/capn-proto-conformance.nra` reads them into the values of the reference's `c++/src/capnp/testdata/pretty.txt`, and checks that `Std.Net.Rpc.CapnProtoWire`'s builder gives `flat` byte for byte.

They come from the capnproto v1.5.0 source archive (the GitHub tag archive, SHA-256 `d5ebdf858e9885c33d4b3f765006d68bd66e9b002bf4d607ff4317ef9c1aac6a`), downloaded with the owner's approval. Only these files were copied, never the tree. Nothing from the archive was built or run.

| File | SHA-256 | Size (bytes) | Copied from |
| --- | --- | --- | --- |
| `binary` | `73a8f3f8712655637b86d18653896d3a94ade8b384e7d82300a81890ba130c04` | 2,816 | `c++/src/capnp/testdata/binary` |
| `flat` | `f7b0a731ec7233ac59aa2e4d42699d66fb5493d83734b54928c9bbced9add972` | 2,808 | `c++/src/capnp/testdata/flat` |
| `segmented` | `f2834e2ba54d148831c9a8bb4f5b7922c909481c8d722eec4460f7a59849ab5f` | 5,520 | `c++/src/capnp/testdata/segmented` |
| `LICENSE` | `9564998c8d7f270a61a8b89869a8d17a9d5e3783b64027788b5e339ec8479e10` | 1,231 | `LICENSE` |

Read but not copied: `doc/encoding.md` (`2384b3294298fea3b4f6ce4625bf5b9937615cd4a6daea991f26d9b4fd6a9324`), the wire format; `c++/src/capnp/test.capnp` (`5ab426b44cac8ad78f031688ccff70de3d7f9636baffa1133d31d30c017984b7`), the `TestAllTypes` schema; `c++/src/capnp/testdata/pretty.txt` (`2685e6b2cdbd0769380c163682cf180cc3fe9d95fb2de8df4111400c927fc3b2`), the expected values; and `c++/src/capnp/test-util.c++`, the order in which `genericInitTestMessage` sets them.

`.gitattributes` marks the three messages binary, so no checkout converts them.
