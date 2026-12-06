int destruction_order = 0;
int order_in_catch = 0;

struct Guard {
	short digit;
	explicit Guard(short value) : digit(value) {}
	~Guard() {
		destruction_order = destruction_order * 10 + digit;
	}
};

void escapeTryWithCleanup() {
	Guard outer_first(1);
	Guard outer_second(2);
	try {
		Guard inner_first(3);
		Guard inner_second(4);
		throw 11;
	} catch (short) {
		destruction_order = -1;
	}
}

enum class ThrowPosition { BeforeTry, AfterTry };

void throwOutsideTry(ThrowPosition position) {
	Guard outer(5);
	if (position == ThrowPosition::BeforeTry) {
		throw 12;
	}
	try {
		Guard inner(6);
	} catch (short) {
		destruction_order = -1;
	}
	throw 12;
}

void catchLocally() {
	Guard outer(7);
	try {
		Guard inner(8);
		throw 13;
	} catch (int value) {
		if (value == 13) {
			order_in_catch = destruction_order;
		}
	}
}

int main() {
	try {
		escapeTryWithCleanup();
		return 1;
	} catch (int value) {
		if (value != 11 || destruction_order != 4321) {
			return 2;
		}
	}

	destruction_order = 0;
	try {
		throwOutsideTry(ThrowPosition::BeforeTry);
		return 3;
	} catch (int value) {
		if (value != 12 || destruction_order != 5) {
			return 4;
		}
	}

	destruction_order = 0;
	try {
		throwOutsideTry(ThrowPosition::AfterTry);
		return 5;
	} catch (int value) {
		if (value != 12 || destruction_order != 65) {
			return 6;
		}
	}

	destruction_order = 0;
	catchLocally();
	if (order_in_catch != 8 || destruction_order != 87) {
		return 7;
	}
	return 0;
}
