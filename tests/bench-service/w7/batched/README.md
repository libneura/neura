# W7 with batched statements

Programs for a comparison, not part of the measurement plan, which uses `../TomcatWrite.java` and `../write.nra`.

- `one-trip/TomcatWrite.java`: BEGIN, both SETs, both INSERTs and COMMIT in one JDBC statement string. `/rollback` answers without using the database.
- `with-commit/TomcatWrite.java`: the SETs and INSERTs in one string, then `commit()`.
- `write.nra`: the same transaction with `Transaction.commit_batch`. It needs a standard library that has `Batch`.

Compile one Java directory with the class path of the reference and put its classes before the reference's: both define the class `TomcatWrite`. Each endpoint answers the five requests of `../probe.py` as the reference does.
