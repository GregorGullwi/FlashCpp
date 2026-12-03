// Each leaf of a namespace-scope array of pointers to rows must receive one
// relocation at its own stride, including non-zero row indices and records.
struct Wide { long long big; short small; };

static int int_cells[512][3];
constinit int (*int_rows[2])[3] = {&int_cells[0], &int_cells[400]};

static short short_cells[64][5];
static short (*short_rows[3])[5] = {&short_cells[1], &short_cells[7], &short_cells[63]};

static Wide record_cells[32][2];
static Wide (*record_rows[2])[2] = {&record_cells[2], &record_cells[15]};

int main() {
	if (sizeof(int_rows) != 2 * sizeof(void*) || sizeof(int[3]) != 3 * sizeof(int) || sizeof(short[5]) != 5 * sizeof(short) || sizeof(Wide[2]) != 2 * sizeof(Wide)) {
		return 1;
	}
	(*int_rows[0])[2] = 42;
	(*int_rows[1])[0] = 40;
	(*short_rows[0])[0] = 7;
	(*short_rows[1])[4] = 8;
	(*short_rows[2])[2] = 9;
	(*record_rows[0])[1].big = 21;
	(*record_rows[1])[0].small = 6;
	if (int_cells[0][2] != 42 || int_cells[400][0] != 40 || int_cells[399][0] != 0 || int_cells[401][0] != 0) {
		return 2;
	}
	if (short_cells[1][0] != 7 || short_cells[7][4] != 8 || short_cells[63][2] != 9 || short_cells[62][2] != 0 || short_cells[6][4] != 0) {
		return 3;
	}
	if (record_cells[2][1].big != 21 || record_cells[15][0].small != 6 || record_cells[14][0].small != 0 || record_cells[16][0].small != 0) {
		return 4;
	}
	return 42;
}
