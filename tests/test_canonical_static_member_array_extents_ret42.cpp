// Static data members publish a canonical type; their nested array extents
// used for storage sizing and initializer packing come from that shape.
struct Pair {
	int lo;
	long long hi;
};

struct Table {
	static Pair cells[2][3];
};

Pair Table::cells[2][3] = {
	{{1, 2LL}, {3, 4LL}, {5, 6LL}},
	{{7, 8LL}, {9, 10LL}, {11, 12LL}}};

int main() {
	const bool sized = sizeof(Table::cells) == sizeof(Pair) * 6;
	const bool first = Table::cells[0][1].lo == 3 && Table::cells[0][2].hi == 6;
	const bool second = Table::cells[1][0].lo == 7 && Table::cells[1][2].hi == 12;
	return sized && first && second ? 42 : 0;
}
