template<class Tag, class T>
struct Select;

template<class T>
struct Select<int, T> {
	using Bound = T;
};

int main() {
	short first = 1;
	short second = 2;
	Select<int, short* const>::Bound pointer = &first;
	pointer = &second;
	return *pointer;
}
