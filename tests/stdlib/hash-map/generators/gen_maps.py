# Generates stdlib/std/collections/int-map.nra and string-map.nra from
# map.nra, the hash map: the same class with the key type fixed and the key operations
# called directly. Rerun after any change to map.nra:
#     python3 -I tests/stdlib/hash-map/generators/gen_maps.py
# With --check it writes nothing and fails when a generated file differs from
# the committed one (the repository checks of Tier 1 run it that way).
import pathlib
import re
import sys

collections = pathlib.Path(__file__).resolve().parents[4] / "stdlib" / "std" / "collections"
src = (collections / "map.nra").read_text(encoding="utf-8")


# Replace the factories together with their attached documentation.
def documented_start(signature):
    return re.search(r'(?m)(?:^    ///[^\n]*\n)*(?=^    ' + re.escape(signature) + ')', src).start()


start = documented_start('export let create = func')
end = documented_start('let spread = func')
body = src[:start] + '@@FACTORIES@@' + src[end:]
# The universal helpers are not needed.
def variant(name, key_type, header, factories, reflowed=()):
    s = body
    s = re.sub(r'(?m)(?:^        ///[^\n]*\n)*^        (?:let|last) (?:hash_of|same):[^\n]*\n', '', s)
    s = s.replace('export let init = func(seal: Seal, hash_table: hash_core.HashCore, hash: func(K) -> uint32, equal: func(K, K) -> bool) {\n            core = hash_table;\n            hash_of = hash;\n            same = equal;\n        };',
                  'export let init = func(seal: Seal, hash_table: hash_core.HashCore) {\n            core = hash_table;\n        };')
    s = s.replace('MapIterator<K, V>', name + 'Iterator<V>')
    s = re.sub(r'\bMapIterator\b', name + 'Iterator', s)
    s = re.sub(r'\bMap<K, V>', name + '<V>', s)
    s = s.replace('class<K, V>', 'class<V>')
    s = re.sub(r'\bK\b', key_type, s)
    s = s.replace('spread(hash_of(key))', 'spread(key.hash_code())')
    s = s.replace('hash_of(stored_keys[entry])', 'stored_keys[entry].hash_code()')
    s = s.replace('same(key, stored_keys[entry])', 'key == stored_keys[entry]')
    # These comparisons run no code of the program, so nothing can change the
    # collection during a search: a match needs no second look at its slot, and
    # the core need not discard an index that it replaces.
    s = re.sub(r'( +)last equal = same\(key, stored_keys\[held\]\);\n +if \(equal\) \{\n(?: +//[^\n]*\n)* +return slots\[slot\] & 1073741823;\n',
               r'\1if (key == stored_keys[held]) {\n\1    return held;\n', s)
    s = re.sub(r'\bcore\.(reset|reindex|rebuild)\(((?:[^()\n]*, )?)true\)', r'core.\1(\2false)', s)
    s = s.replace('export let Map = module (', 'export let ' + name + ' = module (')
    # header comment
    s = s[s.index('export let ' + name + ' = module ('):]
    imports = src[:src.index('\n\n')] + '\n\n'
    s = re.sub(r'\bMap\b', name, s)
    s = imports + header + s
    s = s.replace('@@FACTORIES@@', factories)
    # Lines the longer name pushes past the formatter's width, as `neura fmt` writes them.
    for before, after in reflowed:
        assert s.count(before) == 1, before
        s = s.replace(before, after)
    assert 'K,' not in s and '<K>' not in s and 'hash_of' not in s and 'same(' not in s, [l for l in s.splitlines() if 'K,' in l or '<K>' in l or 'hash_of' in l or 'same(' in l]
    return s

int_header = '''/// @brief Insertion-ordered hash maps with int keys.
/// Keys are compared by numeric value and hashed by their 32-bit pattern.
///
/// Updating an existing value preserves its entry position and iterator validity.
/// Removing and reinserting a key moves its entry to the end. At most
/// `max(size(), 7)` removed entries can remain reachable pending compaction.
/// Iterators and member callbacks detect structural changes and trap with
/// `collection modified during iteration`.
/// @see [Std.Collections.IntMap](https://github.com/libneura/neura/wiki/Stdlib-Collections-IntMap)
.Since("0.1.0")
'''
int_factories = '''    /// @brief Creates an empty map with the default table size.
    export let create = func<V> -> IntMap<V> => new(Seal.Token, hash_core.create());

    /// @brief Creates an empty map sized for `capacity` entries.
    /// Traps with `invalid argument: capacity` outside 0 through 2^29.
    export let with_capacity = func<V>(capacity: int) -> IntMap<V> =>
        new(Seal.Token, hash_core.with_capacity(capacity));

'''
string_header = '''/// @brief Insertion-ordered hash maps with string keys.
/// Keys are compared byte for byte and hashed by folding their bytes from zero.
/// Each step multiplies the previous hash by 31 and adds the byte with 32-bit wraparound.
///
/// Updating an existing value preserves its entry position and iterator validity.
/// Removing and reinserting a key moves its entry to the end. At most
/// `max(size(), 7)` removed entries can remain reachable pending compaction.
/// Iterators and member callbacks detect structural changes and trap with
/// `collection modified during iteration`.
/// @see [Std.Collections.StringMap](https://github.com/libneura/neura/wiki/Stdlib-Collections-StringMap)
.Since("0.1.0")
'''
string_factories = int_factories.replace('IntMap', 'StringMap')
string_reflowed = [(
    '        export override let to_string = func -> string => "StringMapIterator(position " + position.to_string() + ")";\n',
    '        export override let to_string = func -> string =>\n'
    '            "StringMapIterator(position " + position.to_string() + ")";\n')]
generated = {'int-map.nra': variant('IntMap', 'int', int_header, int_factories),
             'string-map.nra': variant('StringMap', 'string', string_header, string_factories, string_reflowed)}
if sys.argv[1:] == ['--check']:
    stale = [name for name, text in generated.items() if (collections / name).read_text(encoding='utf-8') != text]
    for name in stale:
        print(f"stdlib/std/collections/{name} differs from what gen_maps.py generates from map.nra; "
              "rerun the generator (or bring it up to date) and format the result")
    sys.exit(1 if stale else 0)
if sys.argv[1:]:
    sys.exit("usage: gen_maps.py [--check]")
for name, text in generated.items():
    (collections / name).write_text(text, encoding='utf-8', newline='\n')
