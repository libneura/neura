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
