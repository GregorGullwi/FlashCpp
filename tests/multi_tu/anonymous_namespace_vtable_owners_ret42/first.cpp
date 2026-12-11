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

int instantiateOwner() {
	Owner::Inner value;
	return value.value();
}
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

int instantiateOwner() {
	Owner::Inner value;
	return value.value();
}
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

int instantiateOwner() {
	Owner::Inner value;
	return value.value();
}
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
	Outer::Inner* inner_ptr = &inner;
	Box<int>* box_ptr = &box;
	return inner_ptr->value() + box_ptr->value() + named::instantiateOwner() - 13 + same_left::instantiateOwner() - 14 +
		same_right::instantiateOwner() - 15 + instantiateShape() - 19;
}
