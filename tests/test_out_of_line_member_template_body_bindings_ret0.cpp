template<class T>
struct BodyOwner {
	template<class U, int N>
	struct Box {
		template<class V, int M>
		int renamed(V);

		template<class V, int M>
		int original(V);

		template<class... Args>
		int count(Args...);
	};
};

template<class U>
template<class T, int K>
template<class W, int L>
int BodyOwner<U>::Box<T, K>::renamed(W) {
	return 10000 * sizeof(U) + 1000 * sizeof(T) + 100 * sizeof(W) + 10 * K + L;
}

template<class T>
template<class U, int N>
template<class V, int M>
int BodyOwner<T>::Box<U, N>::original(V) {
	return 10000 * sizeof(T) + 1000 * sizeof(U) + 100 * sizeof(V) + 10 * N + M;
}

template<class X>
template<class Y, int K>
template<class... Items>
int BodyOwner<X>::Box<Y, K>::count(Items...) {
	return K + sizeof...(Items);
}

int main() {
	BodyOwner<char>::Box<short, 3> box;
	BodyOwner<short>::Box<char, 7> other;
	if (box.renamed<int, 5>(0) != 12435 || box.original<int, 5>(0) != 12435) {
		return 1;
	}
	if (other.renamed<int, 2>(0) != 21472) {
		return 2;
	}
	return box.count(1, 'c') == 5 ? 0 : 3;
}
