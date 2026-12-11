namespace {
struct Left {
	virtual int left() const { return 1; }
};
struct Right {
	virtual int right() const { return 2; }
};
struct Widget : Left, Right {
	int right() const override { return 22; }
};
}

int secondSecondaryValue() {
	Widget object;
	Right* ptr = &object;
	return ptr->right();
}
