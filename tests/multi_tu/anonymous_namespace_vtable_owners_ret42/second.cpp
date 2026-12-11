namespace {
struct Outer {
	struct Inner {
		long long payload[3];
		virtual int value() const { return 10; }
	};
};

template<class T> struct Box {
	long long payload[2];
	virtual int value() const { return 12; }
};
}

int secondOwnerValues() {
	Outer::Inner inner;
	Box<int> box;
	Outer::Inner* inner_ptr = &inner;
	Box<int>* box_ptr = &box;
	return inner_ptr->value() + box_ptr->value();
}
