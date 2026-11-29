namespace ns {
	template<typename T>
	int select(T*) {
		return 7;
	}

	template<typename T>
	int select(T) {
		return 42;
	}
}

template<typename U>
int call_explicit(U value) {
	return ns::select<int>(value);
}

int main() {
	int value = 1;
	// Both calls supply the same explicit template argument to ns::select.
	if (call_explicit<int>(value) != 42) {
		return 1;
	}
	return call_explicit<int*>(&value);
}
