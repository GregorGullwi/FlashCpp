template<class T, int N, const int* P> struct Entry {
	int read() const { return N; }
};

template<class T> struct Holder {
	Entry<T, 7, nullptr> item;
};

int main() {
	Holder<short> holder;
	return holder.item.read() == 7 ? 0 : 1;
}
