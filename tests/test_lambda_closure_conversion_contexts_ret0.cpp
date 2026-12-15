// Captureless closure-to-function-pointer conversion must lower from the
// boundary-4 expression result in every conversion context: initialization,
// assignment, call argument, unary operand, and return. Mixed native widths,
// a struct return, and a function template exercise the published signature.

struct Box {
	long long high;
	long long low;

	Box(int value) : high(value), low(value + 1) {}
};

template <typename T>
T call_through_pointer(T (*function)(T), T value) {
	return function(value);
}

template <typename T>
T (*round_trip(T (*function)(T)))(T) {
	return function;
}

static int calls = 0;

static short (*make_narrow())(signed char) {
	return [](signed char value) {
		++calls;
		return static_cast<short>(value + 1);
	};
}

int main() {
	auto narrow = [](signed char value) -> short {
		++calls;
		return static_cast<short>(value + 1);
	};

	short (*initialized)(signed char) = narrow;
	short (*assigned)(signed char) = nullptr;
	assigned = narrow;
	if (initialized(40) != 41 || assigned(41) != 42) {
		return 1;
	}
	if (call_through_pointer<short>(narrow, 41) != 42) {
		return 2;
	}
	short (*plussed)(signed char) = +narrow;
	if (plussed(41) != 42) {
		return 3;
	}
	short (*returned)(signed char) = make_narrow();
	if (returned(41) != 42) {
		return 4;
	}
	short (*nested)(signed char) = round_trip<short>(narrow);
	if (nested(40) != 41) {
		return 5;
	}

	Box (*box_factory)(int) = +[](int value) { return Box(value); };
	Box box = box_factory(41);
	if (box.high != 41 || box.low != 42) {
		return 6;
	}

	auto wide = [](long long value) { return value + 1; };
	long long (*wide_pointer)(long long) = wide;
	if (wide_pointer(41LL) != 42LL) {
		return 7;
	}
	if (calls != 6) {
		return 8;
	}
	return 0;
}
