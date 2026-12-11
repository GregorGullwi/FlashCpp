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

namespace named {
namespace {
struct Owner {
	struct Inner {
		int payload;
		virtual int value() const { return 13; }
	};
};
}
}

namespace same_left {
namespace {
struct Owner {
	struct Inner {
		int payload;
		virtual int value() const { return 14; }
	};
};
}
}

namespace same_right {
namespace {
struct Owner {
	struct Inner {
		int payload;
		virtual int value() const { return 15; }
	};
};
}
}

namespace {
namespace {
template<class T> struct Shape {
	T payload;
	virtual int value() const { return 19; }
};

int instantiateShape() {
	Shape<int> shape;
	return shape.value();
}
}
}

int firstOwnerValues() {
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
