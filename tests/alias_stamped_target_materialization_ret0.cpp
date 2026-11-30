// Materializing an alias whose target names a template parameter must project
// the structural TemplateDeclId and parameter index even when the bound
// argument is a template specialization or a dependent member alias. The
// projected identity must not erase a stamp already on the materialized type.
template <class T>
struct Box {
	T value;
};

template <class T>
using Row = T[3];

using ConcreteBoxRow = Row<Box<int>>;

template <class T>
struct Provider {
	using Grid = T[2][3];
};

template <class U>
using DepGrid = typename Provider<U>::Grid;

static_assert(__is_same(ConcreteBoxRow, Box<int>[3]));
static_assert(__is_same(DepGrid<char>, char[2][3]));
static_assert(sizeof(ConcreteBoxRow) == 3 * sizeof(Box<int>));
static_assert(sizeof(DepGrid<char>) == 6);

template <class U>
int check() {
	Row<U> rows{};
	DepGrid<U> grid{};
	return static_cast<int>(sizeof(rows) / sizeof(U) + sizeof(grid) / sizeof(U));
}

int main() {
	ConcreteBoxRow rows{{1}, {2}, {3}};
	DepGrid<char> grid{};
	grid[0][0] = 'a';
	grid[1][2] = 'f';
	int result = 0;
	if (rows[2].value != 3 || sizeof(rows) != 3 * sizeof(int)) result |= 1;
	if (grid[1][2] != 'f' || sizeof(grid) != 6) result |= 2;
	if (check<int>() != 9 || check<char>() != 9) result |= 4;
	return result;
}
