template<class T, int P>
struct Owner {
	template<class V, int N>
	int renamed(V);

	template<class V, int N>
	int original(V);
};

template<class V, int N>
template<class T, int P>
int Owner<V, N>::renamed(T) {
	return 10000 * sizeof(V) + 100 * sizeof(T) + 10 * N + P;
}

template<class T, int P>
template<class V, int N>
int Owner<T, P>::original(V) {
	return 10000 * sizeof(T) + 100 * sizeof(V) + 10 * P + N;
}

int main() {
	Owner<char, 3> first;
	Owner<short, 7> second;
	if (first.renamed<int, 5>(0) != 10435 || first.original<int, 5>(0) != 10435) {
		return 1;
	}
	return second.renamed<int, 2>(0) == 20472 ? 0 : 2;
}
