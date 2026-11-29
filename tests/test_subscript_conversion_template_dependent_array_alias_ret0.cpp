template<class T>
using ArrayRef = T (&)[3];

template<class T>
using MatrixRef = T (&)[2][3];

template<class T>
using Pointer = T*;

template<class T>
struct ArraySource {
	T data[3];

	template<class U = void>
	operator ArrayRef<T>() { return data; }
};

template<class T>
struct MatrixSource {
	T data[2][3];

	template<class U = void>
	operator MatrixRef<T>() { return data; }
};

template<class T>
struct PointerSource {
	T data[3];

	template<class U = void>
	operator Pointer<T>() { return data; }
};

int main() {
	ArraySource<int> source;
	source.data[1] = 42;
	if (source[1] != 42 || 1[source] != 42) {
		return 1;
	}
	source[2] = 7;
	if (source.data[2] != 7) {
		return 2;
	}

	MatrixSource<long> matrix;
	matrix.data[1][2] = 23;
	if (matrix[1][2] != 23 || sizeof(matrix[0]) != 3 * sizeof(long)) {
		return 3;
	}

	PointerSource<short> pointers{{11, 22, 33}};
	return pointers[2] == 33 ? 0 : 4;
}
