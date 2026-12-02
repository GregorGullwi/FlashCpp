// Virtual dispatch through a secondary polymorphic base requires that base's
// vptr to be initialized at its own offset, not only the primary vptr.

struct Left {
	virtual int left() const { return 1; }
	int left_value;
};

struct Right {
	virtual int right() const { return 2; }
	int right_value;
};

struct Combined : Left, Right {
	int left() const override { return 10; }
	int right() const override { return 20; }
	int combined_value;
};

struct Other : Left, Right {
	int left() const override { return 30; }
	int right() const override { return 40; }
};

struct Plain {
	int plain_value;
};

struct RightAfterPlain : Plain, Right {
	int right() const override { return 50; }
};

struct DiamondBase {
	virtual int diamond() { return 1; }
	int diamond_value;
};

struct DiamondLeft : DiamondBase {};

struct DiamondRight : DiamondBase {};

struct Diamond : DiamondLeft, DiamondRight {
	int diamond() override { return 60; }
};

Combined global_combined;
Other global_other;
RightAfterPlain global_after_plain;
Diamond global_diamond;

struct Holder {
	static Combined value;
};

Combined Holder::value;

static int checkLeft(Left& object) {
	return object.left();
}

static int checkRight(Right& object) {
	return object.right();
}

int main() {
	Combined combined;
	Left& left = combined;
	Right& right = combined;
	if (left.left() != 10) {
		return 1;
	}
	if (right.right() != 20) {
		return 2;
	}
	if (checkLeft(combined) != 10) {
		return 3;
	}
	if (checkRight(combined) != 20) {
		return 4;
	}
	combined.left_value = 5;
	combined.right_value = 6;
	combined.combined_value = 7;
	if (combined.left_value != 5 || combined.right_value != 6 || combined.combined_value != 7) {
		return 5;
	}
	if (left.left_value != 5 || right.right_value != 6) {
		return 6;
	}

	Other other;
	Left& other_left = other;
	Right& other_right = other;
	if (other_left.left() != 30) {
		return 7;
	}
	if (other_right.right() != 40) {
		return 8;
	}

	RightAfterPlain after_plain;
	Right& plain_right = after_plain;
	if (plain_right.right() != 50) {
		return 9;
	}
	after_plain.plain_value = 11;
	after_plain.right_value = 12;
	if (after_plain.plain_value != 11 || after_plain.right_value != 12) {
		return 10;
	}

	Left& global_left = global_combined;
	Right& global_right = global_combined;
	if (global_left.left() != 10) {
		return 11;
	}
	if (global_right.right() != 20) {
		return 12;
	}
	global_combined.left_value = 21;
	global_combined.right_value = 22;
	if (global_left.left_value != 21 || global_right.right_value != 22) {
		return 13;
	}
	Right& global_other_right = global_other;
	if (global_other_right.right() != 40) {
		return 14;
	}
	Right& global_plain_right = global_after_plain;
	if (global_plain_right.right() != 50) {
		return 15;
	}

	Left& member_left = Holder::value;
	Right& member_right = Holder::value;
	if (member_left.left() != 10) {
		return 16;
	}
	if (member_right.right() != 20) {
		return 17;
	}
	Holder::value.left_value = 31;
	Holder::value.right_value = 32;
	if (member_left.left_value != 31 || member_right.right_value != 32) {
		return 18;
	}

	Diamond diamond;
	DiamondLeft& diamond_left = diamond;
	DiamondRight& diamond_right = diamond;
	DiamondBase& diamond_left_base = diamond_left;
	DiamondBase& diamond_right_base = diamond_right;
	if (diamond_left_base.diamond() != 60) {
		return 19;
	}
	if (diamond_right_base.diamond() != 60) {
		return 20;
	}
	DiamondLeft& global_diamond_left = global_diamond;
	DiamondRight& global_diamond_right = global_diamond;
	DiamondBase& global_diamond_left_base = global_diamond_left;
	DiamondBase& global_diamond_right_base = global_diamond_right;
	if (global_diamond_left_base.diamond() != 60) {
		return 21;
	}
	if (global_diamond_right_base.diamond() != 60) {
		return 22;
	}
	return 0;
}
