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

namespace named {
namespace {
struct Owner {
	struct Inner {
		long long payload[2];
		virtual int value() const { return 16; }
	};
};
}
}

namespace same_left {
namespace {
struct Owner {
	struct Inner {
		long long payload[2];
		virtual int value() const { return 17; }
	};
};
}
}

namespace same_right {
namespace {
struct Owner {
	struct Inner {
		long long payload[2];
		virtual int value() const { return 18; }
	};
};
}
}

namespace {
namespace {
template<class T> struct Shape {
	T payload;
	virtual int value() const { return 20; }
};

int instantiateShape() {
	Shape<int> shape;
	return shape.value();
}
}
}

int secondOwnerValues() {
	Outer::Inner inner;
	Box<int> box;
	named::Owner::Inner named_inner;
	same_left::Owner::Inner left_inner;
	same_right::Owner::Inner right_inner;
	Outer::Inner* inner_ptr = &inner;
	Box<int>* box_ptr = &box;
	(void)named_inner;
	(void)left_inner;
	(void)right_inner;
	return inner_ptr->value() + box_ptr->value();
}
