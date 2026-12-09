namespace abi_assign {
template<class T>
struct Value {
	T number;

	Value& operator=(const Value& other) {
		number = other.number + 1;
		return *this;
	}

	Value& operator=(Value&& other) {
		number = other.number + 2;
		return *this;
	}

	Value& operator=(T other) {
		number = other;
		return *this;
	}
};

long long use_assignment() {
	Value<long long> first{12LL};
	Value<long long> copy{0LL};
	Value<long long> moved{0LL};
	copy = first;
	moved = static_cast<Value<long long>&&>(copy);
	copy.operator=(first);
	moved.operator=(static_cast<Value<long long>&&>(copy));
	const long long copy_move_sum = copy.number + moved.number;
	copy = 21LL;
	moved.operator=(34LL);
	return copy.number == 21LL && moved.number == 34LL ? copy_move_sum : 0LL;
}
}
