// A row index that is not a constant expression must remain rejected even
// though the base is an uninitialized static array.
static int cells[512][3];
int runtime_index() { return 400; }

constinit int (*row)[3] = &cells[runtime_index()];
