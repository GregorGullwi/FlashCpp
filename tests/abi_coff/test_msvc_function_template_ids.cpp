// Clang-pinned COFF corpus for canonical MSVC function-template ids. No includes.
namespace test_msvc_function_template_ids {
struct Narrow {
	short value;
};

struct Wide {
	long long value;
};

template<class T> T test_msvc_function_template_ids_identity(T value) {
	return value;
}

template<> int test_msvc_function_template_ids_identity<int>(int value) {
	return value + 1;
}

template<> long long test_msvc_function_template_ids_identity<long long>(long long value) {
	return value + 2LL;
}

template<class First, class Second> First test_msvc_function_template_ids_mixed(First first, Second) {
	return first;
}

template<> Wide test_msvc_function_template_ids_mixed<Wide, short>(Wide first, short) {
	return first;
}

template<class T> T test_msvc_function_template_ids_repeated(T first, T) {
	return first;
}

template<> Narrow test_msvc_function_template_ids_repeated<Narrow>(Narrow first, Narrow) {
	return first;
}

int test_msvc_function_template_ids_control(int value) {
	return value;
}

struct Holder {
	template<class T> T test_msvc_function_template_ids_member(T value) const {
		return value;
	}
};

template<> short Holder::test_msvc_function_template_ids_member<short>(short value) const {
	return static_cast<short>(value + 3);
}

struct StaticHolder {
	template<class T> static T test_msvc_function_template_ids_scale(T value) {
		return value + value;
	}
};

template<> long long StaticHolder::test_msvc_function_template_ids_scale<long long>(long long value) {
	return value + value + 1LL;
}
}
