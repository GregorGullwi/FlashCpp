namespace {
struct Widget {
	virtual int value() const { return 22; }
};
}

int secondVirtualValue() {
	Widget object;
	Widget* ptr = &object;
	return ptr->value();
}
