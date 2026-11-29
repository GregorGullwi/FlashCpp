template<class T>
using Ref = T&;

template<class T>
using PointerToForwardedReference = Ref<T>*;

using Invalid = PointerToForwardedReference<int>;

int main() {
	return 0;
}
