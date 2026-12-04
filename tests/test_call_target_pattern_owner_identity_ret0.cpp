// Direct calls must select the concrete member of an instantiated class-template
// specialization, not a stale descriptor left over from the pattern owner. The
// members deliberately share one name and differ in their return values so the
// wrong target shows up as a failing runtime check.

template <typename T>
struct Select {
	int pick() {
		return 11;
	}
};

template <typename T>
struct Select<T*> {
	int pick() {
		return 22;
	}
};

template <>
struct Select<long> {
	int pick() {
		return 33;
	}
};

struct Plain {
	int pick() {
		return 44;
	}
};

template <typename T>
struct Dispatch {
	template <typename U>
	static int tag() {
		return static_cast<int>(sizeof(T)) + static_cast<int>(sizeof(U));
	}
};

template <typename T>
struct Dispatch<T*> {
	template <typename U>
	static int tag() {
		return static_cast<int>(sizeof(T)) + 2 * static_cast<int>(sizeof(U));
	}
};

template <typename T>
int callPick(T& value) {
	return value.pick();
}

template <typename T>
int callTag() {
	return Dispatch<T*>::template tag<short>();
}

int main() {
	Select<int*> pointer_select;
	Select<int> value_select;
	Select<long> wide_select;
	Plain plain;
	if (callPick(pointer_select) != 22) {
		return 1;
	}
	if (pointer_select.pick() != 22) {
		return 2;
	}
	if (callPick(value_select) != 11) {
		return 3;
	}
	if (value_select.pick() != 11) {
		return 4;
	}
	if (callPick(wide_select) != 33) {
		return 5;
	}
	if (wide_select.pick() != 33) {
		return 6;
	}
	if (callPick(plain) != 44) {
		return 7;
	}
	if (plain.pick() != 44) {
		return 8;
	}
	if (callTag<int>() != static_cast<int>(sizeof(int)) + 2 * static_cast<int>(sizeof(short))) {
		return 9;
	}
	if (Dispatch<int*>::tag<short>() != static_cast<int>(sizeof(int)) + 2 * static_cast<int>(sizeof(short))) {
		return 10;
	}
	if (Dispatch<long long>::tag<short>() != static_cast<int>(sizeof(long long)) + static_cast<int>(sizeof(short))) {
		return 11;
	}
	return 0;
}
