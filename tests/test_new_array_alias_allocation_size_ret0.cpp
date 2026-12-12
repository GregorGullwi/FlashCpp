// [expr.new]: a typedef-name that denotes an array is the allocated object, so
// its extents multiply the allocation size and the element stride of an array
// new-expression. `new Row[2]` for Row = int[16] allocates 32 ints and yields
// int (*)[16], not an int[2]. The stored TypeSpecifierNode keeps the extents
// beside an element-sized size field, so lowering must not use that field as
// the complete object size. Every allocation is filled to its last byte so an
// undersized allocation corrupts the heap or fails the value checks.
using Row = int[16];
using Wide = long long[8];
using Bytes = char[32];

template <class T>
struct Box {
	T value;
};
using Boxes = Box<int>[8];

int main() {
	int (*rows)[16] = new Row[2];
	for (int i = 0; i < 2; ++i) {
		for (int j = 0; j < 16; ++j) {
			rows[i][j] = i * 16 + j;
		}
	}
	int row_ok = 1;
	for (int i = 0; i < 2; ++i) {
		for (int j = 0; j < 16; ++j) {
			if (rows[i][j] != i * 16 + j) {
				row_ok = 0;
			}
		}
	}
	delete[] rows;
	if (row_ok != 1) {
		return 1;
	}

	long long (*wides)[8] = new Wide[2];
	for (int i = 0; i < 2; ++i) {
		for (int j = 0; j < 8; ++j) {
			wides[i][j] = 100LL + i * 8 + j;
		}
	}
	int wide_ok = 1;
	for (int i = 0; i < 2; ++i) {
		for (int j = 0; j < 8; ++j) {
			if (wides[i][j] != 100LL + i * 8 + j) {
				wide_ok = 0;
			}
		}
	}
	delete[] wides;
	if (wide_ok != 1) {
		return 2;
	}

	char (*bytes)[32] = new Bytes[2];
	for (int i = 0; i < 2; ++i) {
		for (int j = 0; j < 32; ++j) {
			bytes[i][j] = static_cast<char>(i * 32 + j + 1);
		}
	}
	int bytes_ok = 1;
	for (int i = 0; i < 2; ++i) {
		for (int j = 0; j < 32; ++j) {
			if (bytes[i][j] != static_cast<char>(i * 32 + j + 1)) {
				bytes_ok = 0;
			}
		}
	}
	delete[] bytes;
	if (bytes_ok != 1) {
		return 3;
	}

	Box<int> (*boxes)[8] = new Boxes[2];
	for (int i = 0; i < 2; ++i) {
		for (int j = 0; j < 8; ++j) {
			boxes[i][j].value = 1000 + i * 8 + j;
		}
	}
	int boxes_ok = 1;
	for (int i = 0; i < 2; ++i) {
		for (int j = 0; j < 8; ++j) {
			if (boxes[i][j].value != 1000 + i * 8 + j) {
				boxes_ok = 0;
			}
		}
	}
	delete[] boxes;
	if (boxes_ok != 1) {
		return 4;
	}

	return 0;
}
