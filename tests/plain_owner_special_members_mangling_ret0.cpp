namespace plain_owner_special {
struct Small {
	int value;
	Small();
	Small(const Small& other);
	Small& operator=(const Small& other);
};

Small::Small() : value(0) {}
Small::Small(const Small& other) : value(other.value) {}
Small& Small::operator=(const Small& other) {
	value = other.value;
	return *this;
}

struct VirtualDerived : virtual Small {
	long long extra;
	VirtualDerived();
};

VirtualDerived::VirtualDerived() : Small(), extra(7LL) {}

template<class T> struct Control { T value; };
long long control(Control<unsigned long long> value) { return static_cast<long long>(value.value); }

int check() {
	Small first;
	first.value = 7;
	Small copy(first);
	Small assigned;
	assigned = copy;
	VirtualDerived derived;
	const Control<unsigned long long> control_value{11ULL};
	return first.value == 7 && copy.value == 7 && assigned.value == 7 && derived.value == 0 && derived.extra == 7LL &&
		control(control_value) == 11LL ? 0 : 1;
}
}

int main() {
	return plain_owner_special::check();
}
