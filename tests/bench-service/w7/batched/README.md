# W7 with batched statements

Programs for a comparison, not part of the measurement plan, which uses `../TomcatWrite.java` and `../write.nra`.

- `one-trip/TomcatWrite.java`: BEGIN, both SETs, both INSERTs and COMMIT in one JDBC statement string. `/rollback` sends the first INSERT with a ROLLBACK after it, as the reference does in several trips.
- `with-commit/TomcatWrite.java`: the SETs and INSERTs in one string, then `commit()`.
- `write.nra`: the same transaction with `Transaction.commit_batch`. It needs a standard library that has `Batch`.
- `plan-draft.json`: a proposal for letting both sides of the measurement plan use them. It is not in force.

Compile one Java directory with the class path of the reference and put its classes before the reference's: both define the class `TomcatWrite`. Each endpoint answers the five requests of `../probe.py` as the reference does.
