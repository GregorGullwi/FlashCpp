namespace {
struct Widget {
	virtual int value() const { return 20; }
};
}

int firstVirtualValue() {
	Widget object;
	Widget* ptr = &object;
	return ptr->value();
}
