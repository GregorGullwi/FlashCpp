// Array members with interleaved declarator spines take their extents from the
// canonical type published for the member, not from the flat descriptor. The
// mix covers pointer-to-row arrays of two native widths, a member-pointer
// spine into an array, and an array of function pointers.
struct Cell {
	int value;
	long long big;
	int values[2];
};

struct Holder {
	int (*rows[2])[3];
	long long (*wide[2])[2];
	int (Cell::*members[2])[2];
	int (*ops[2])(int);
};

int row0[3] = {1, 2, 3};
int row1[3] = {4, 5, 6};
long long wide0[2] = {7, 8};
long long wide1[2] = {9, 10};

int increment(int value) { return value + 1; }
int decrement(int value) { return value - 1; }

int main() {
	Cell cell{11, 12, {21, 22}};
	Holder holder{{&row0, &row1}, {&wide0, &wide1}, {&Cell::values, &Cell::values}, {&increment, &decrement}};
	const bool rows_ok = holder.rows[1][0][2] == 6 && holder.rows[0][0][0] == 1;
	const bool wide_ok = holder.wide[1][0][1] == 10;
	const bool member_ok = (cell.*holder.members[0])[1] == 22;
	const bool ops_ok = holder.ops[0](4) == 5 && holder.ops[1](9) == 8;
	return rows_ok && wide_ok && member_ok && ops_ok ? 42 : 0;
}
