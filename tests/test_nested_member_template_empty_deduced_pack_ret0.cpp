// A nested variadic member template called without arguments must deduce its
// parameter pack as empty. The result depends on both enclosing template
// arguments, so a wrong or guessed owner cannot make either check pass.
template <class T>
struct Owner {
	template <class U>
	struct Box {
		template <class... Args>
		int count(Args...) {
			return static_cast<int>(sizeof(T) + sizeof(U) + sizeof...(Args));
		}
	};
};

int main() {
	Owner<char>::Box<short> small_box;
	Owner<int>::Box<long long> large_box;
	if (small_box.count() != 3) {
		return 1;
	}
	if (large_box.count() != 12) {
		return 2;
	}
	if (small_box.count(1, 2.0, 'c') != 6) {
		return 3;
	}
	return 0;
}
