// A namespace-scope pointer to a row of an otherwise uninitialized static
// array must constant-evaluate with the canonical array-object stride.
struct Wide { long long big; short small; };

static int int_cells[512][3];
constinit int (*int_row)[3] = &int_cells[400];

static short short_cells[64][5];
constinit short (*short_row)[5] = &short_cells[7];

static Wide record_cells[32][2];
constinit Wide (*record_row)[2] = &record_cells[9];

int main() {
	if (sizeof(*int_row) != 3 * sizeof(int) || sizeof(*short_row) != 5 * sizeof(short) || sizeof(*record_row) != 2 * sizeof(Wide)) {
		return 1;
	}
	(*int_row)[1] = 42;
	(*short_row)[3] = 7;
	(*record_row)[0].big = 21;
	(*record_row)[1].small = 6;
	if (int_cells[400][1] != 42 || int_cells[399][1] != 0 || int_cells[401][1] != 0) {
		return 2;
	}
	if (short_cells[7][3] != 7 || short_cells[6][3] != 0 || short_cells[8][3] != 0) {
		return 3;
	}
	if (record_cells[9][0].big != 21 || record_cells[9][1].small != 6 || record_cells[8][0].big != 0 || record_cells[10][0].big != 0) {
		return 4;
	}
	return 42;
}
