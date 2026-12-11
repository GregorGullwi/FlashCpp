namespace {
struct Outer {
	struct Inner {
		unsigned short payload;
		virtual int value() const { return 9; }
	};
};

template<class T> struct Box {
	T payload;
	virtual int value() const { return 11; }
};
}

int firstOwnerValues() {
	Outer::Inner inner;
	Box<int> box;
	Outer::Inner* inner_ptr = &inner;
	Box<int>* box_ptr = &box;
	return inner_ptr->value() + box_ptr->value();
}
