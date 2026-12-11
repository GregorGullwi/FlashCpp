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
		long long payload[2];
		virtual int value() const { return 17; }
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
		long long payload[2];
		virtual int value() const { return 18; }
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
	Outer::Inner* inner_ptr = &inner;
	Box<int>* box_ptr = &box;
	return inner_ptr->value() + box_ptr->value() + named::instantiateOwner() - 16 + same_left::instantiateOwner() - 17 +
		same_right::instantiateOwner() - 18 + instantiateShape() - 20;
}
