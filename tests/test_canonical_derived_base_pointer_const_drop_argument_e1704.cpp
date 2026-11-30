struct Base {};

template<class T>
struct Derived : Base {
	T value;
};

void accept(Base*);

int main() {
	using Pointer = const Derived<short>*;
	Pointer pointer = nullptr;
	accept(static_cast<Pointer>(pointer));
}
