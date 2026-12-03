// QualLookup derives a member-access result from the canonical member-pointer
// shape, not from flat pointer levels. The members use two native widths so a
// wrong pointee cannot pass by accident: the array member pointers keep their
// bounds and the pointer member pointer keeps its indirection and is writable.
using Row = int[3];
using WideRow = long long[2];

struct Owner {
	Row row;
	WideRow wide;
	int* pointer;
};

int main() {
	Owner owner{{3, 5, 7}, {9LL, 11LL}, nullptr};
	owner.pointer = &owner.row[1];
	int (Owner::*row_pointer)[3] = &Owner::row;
	long long (Owner::*wide_pointer)[2] = &Owner::wide;
	int* Owner::*pointer_pointer = &Owner::pointer;
	if ((owner.*row_pointer)[2] != 7) {
		return 1;
	}
	if ((owner.*wide_pointer)[1] != 11LL) {
		return 2;
	}
	if (*(owner.*pointer_pointer) != 5) {
		return 3;
	}
	(owner.*pointer_pointer) = &owner.row[0];
	if (*(owner.*pointer_pointer) != 3) {
		return 4;
	}
	return 42;
}
