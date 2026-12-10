// [basic.def.odr]: naming NullPolymorphic only as a pointer-to-member owner
// does not ODR-use the class, so this translation unit must not emit its
// constructor body, vftable, or RTTI. The constructed classes below must keep
// their vftable and RTTI so virtual dispatch and typeid stay correct.
#include <typeinfo>

struct NullPolymorphic {
	virtual int inspect() const = 0;
	int value;
};

template<int NullPolymorphic::* Member>
int null_member_polymorphic(short input) {
	return Member == nullptr ? input + 7 : -1;
}

struct Polymorphic {
	virtual int inspect() const = 0;
	int value;
};

struct Concrete : Polymorphic {
	int inspect() const override {
		return value;
	}
};

struct DefaultInitialized {
	virtual int inspect() const {
		return payload + 1;
	}
	int payload = 34;
};

int main() {
	Concrete concrete;
	concrete.value = 35;
	const Polymorphic& view = concrete;
	const bool dynamic_type_matches = typeid(view) == typeid(Concrete);
	const bool dispatch_works = view.inspect() == 35;
	DefaultInitialized defaulted;
	const bool default_member_initialized = defaulted.inspect() == 35;
	const bool member_pointer_is_null = null_member_polymorphic<nullptr>(35) == 42;
	return dynamic_type_matches && dispatch_works && default_member_initialized && member_pointer_is_null ? 0 : 1;
}
