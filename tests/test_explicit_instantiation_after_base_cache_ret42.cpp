template<class T> struct CachedBase {
	T value;
};

struct Derived : CachedBase<int> {};
template struct CachedBase<int>;

int main() {
	Derived object;
	object.value = 42;
	return object.value;
}
