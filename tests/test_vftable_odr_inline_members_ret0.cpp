// [class.mfct]/1 and [class.dtor]/1: a member function defined inside its class
// is inline, so a translation unit that never ODR-uses the class must not emit
// its constructor, destructor, vftable, or RTTI. A function-local class obeys
// the same rules. The constructed classes below must still publish their
// vftable and RTTI, so virtual dispatch and typeid keep observing the dynamic
// type.

struct InlineVirtual {
	virtual int inspect() const {
		return 3;
	}
};

struct InlineVirtualDtor {
	virtual ~InlineVirtualDtor() {}
	virtual int inspect() const {
		return 4;
	}
};

struct ExplicitConstructorAndVirtual {
	ExplicitConstructorAndVirtual() : payload(5) {}
	virtual int inspect() const {
		return payload;
	}
	int payload;
};

struct Abstract {
	virtual int inspect() const = 0;
	virtual ~Abstract() {}
};

struct Concrete : Abstract {
	int inspect() const override {
		return payload;
	}
	int payload = 6;
};

static int localPolymorphicValue() {
	struct LocalPolymorphic {
		virtual int inspect() const {
			return 7;
		}
	};
	LocalPolymorphic object;
	LocalPolymorphic copy = object;
	return copy.inspect();
}

int main() {
	InlineVirtual plain;
	const bool inline_virtual_works = plain.inspect() == 3;

	InlineVirtualDtor destroyed;
	const bool inline_destructor_works = destroyed.inspect() == 4;

	ExplicitConstructorAndVirtual constructed;
	const bool explicit_constructor_works = constructed.inspect() == 5;

	Concrete concrete;
	const Abstract& view = concrete;
	const bool dynamic_type_matches = typeid(view) == typeid(Concrete);
	const bool virtual_dispatch_works = view.inspect() == 6;

	Abstract* heap = new Concrete();
	const bool heap_dispatch_works = heap->inspect() == 6;
	delete heap;

	const bool local_class_works = localPolymorphicValue() == 7;
	return inline_virtual_works && inline_destructor_works && explicit_constructor_works && dynamic_type_matches &&
			virtual_dispatch_works && heap_dispatch_works && local_class_works
		? 0
		: 1;
}
