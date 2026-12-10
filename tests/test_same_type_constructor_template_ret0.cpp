// A same-type initializer must rank a viable constructor template beside the
// ordinary copy constructor. For a mutable lvalue the template deduces T = S&,
// binds S& and outranks the const S& copy constructor.
struct TemplateWinner {
	int marker;
	TemplateWinner(int v) : marker(v) {}
	TemplateWinner(const TemplateWinner& other) : marker(other.marker + 10) {}
	template<typename T> TemplateWinner(T&& other) : marker(100) { (void)other; }
};

int main() {
	TemplateWinner source(1);
	TemplateWinner from_lvalue = source;
	if (from_lvalue.marker != 100) {
		return 1;
	}

	const TemplateWinner const_source(2);
	TemplateWinner from_const = const_source;
	return from_const.marker == 12 ? 0 : 2;
}
