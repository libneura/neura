/* C names that are reserved words in Neura: the importer appends '_' to
   each, wherever it declares one (a function, a field, a parameter). */
struct span {
    int first;
    int last;
};

int select(int last, struct span *with);

/* One field for each reserved word: the importer takes the words from the
   lexer's list, so a word that leaves that list fails the check below. */
struct words {
    int record;
    int last;
    int virtual;
    int extension;
    int defer;
    int using;
    int scope;
    int spawn;
    int select;
    int iterator;
    int loop;
    int unless;
    int with;
    int mut;
    int sealed;
    int synchronized;
};

/* C names that are Neura's built-in type names get the same '_': a struct
   named List becomes the class List_, since no Neura class may be named
   List (E0589). The importer takes the names from the lexer's list. */
struct List {
    int count;
};

typedef char *string;

int count_of(struct List *items, string name);
