// Two namespaces each declare an Owner class template with a nested Box member
// class template. Instantiating second::Owner<T>::Box<U> must run the body from
// the second namespace, not the first one that happens to share the owner-relative
// Owner::Box spelling. Mixed native widths and a struct case make the selected
// body observable through the process return code.
namespace first {
template <typename T>
struct Owner {
	template <typename U>
	struct Box {
		static constexpr int marker() {
			return 1;
		}
		int value() const {
			return static_cast<int>(sizeof(T) + sizeof(U)) + 100;
		}
	};
};
}

namespace second {
template <typename T>
struct Owner {
	template <typename U>
	struct Box {
		static constexpr int marker() {
			return 2;
		}
		int value() const {
			return static_cast<int>(sizeof(T) + sizeof(U)) + 200;
		}
	};
};
}

struct Wide {
	unsigned long long high;
	unsigned short low;
};

int main() {
	first::Owner<short>::Box<int> first_box;
	second::Owner<int>::Box<short> narrow_box;
	second::Owner<Wide>::Box<unsigned long long> wide_box;
	const int first_ok = first_box.value() == static_cast<int>(sizeof(short) + sizeof(int)) + 100 && first_box.marker() == 1 ? 0 : 1;
	const int narrow_ok = narrow_box.value() == static_cast<int>(sizeof(int) + sizeof(short)) + 200 ? 0 : 2;
	const int wide_ok = wide_box.value() == static_cast<int>(sizeof(Wide) + sizeof(unsigned long long)) + 200 ? 0 : 4;
	return first_ok + narrow_ok + wide_ok + (narrow_box.marker() == 2 ? 0 : 8);
}
