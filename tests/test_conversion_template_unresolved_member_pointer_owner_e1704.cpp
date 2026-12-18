// Speculative conversion-function template deduction against a member-pointer
// target with an unresolved owner spelling must reject as a non-viable call
// instead of failing with an internal member-pointer publication error.
struct Source {
	template <class T>
	operator T() const {
		return T{};
	}
};

int take(int Missing::* pointer) {
	return pointer == nullptr ? 42 : 1;
}

int main() {
	return take(Source{});
}
