// Class and class-template-specialization typeid operands must publish their
// canonical TypeId, so ELF _ZTS/_ZTI names are the Itanium encoding of that
// type instead of the registry spelling (which carries a $hash for a
// specialization). The declared canonical symbols below have to link, and their
// name strings have to match the encoding clang emits. Pointer and
// member-pointer controls keep their existing canonical identities.
namespace rtti_class_names {
template <class T> struct Box { T value; };
struct Owner { struct Inner { long value; }; };
}

#if defined(__ELF__)
extern const char _ZTIN16rtti_class_names3BoxIiEE[];
extern const char _ZTSN16rtti_class_names3BoxIiEE[];
extern const char _ZTIN16rtti_class_names5Owner5InnerE[];
extern const char _ZTSN16rtti_class_names5Owner5InnerE[];

static bool sameText(const char* value, const char* expected) {
	while (*expected != '\0') {
		if (*value != *expected) {
			return false;
		}
		++value;
		++expected;
	}
	return *value == '\0';
}
#endif

int main() {
	const void* box_int_id = typeid(rtti_class_names::Box<int>);
	const void* box_long_id = typeid(rtti_class_names::Box<long long>);
	const void* nested_id = typeid(rtti_class_names::Owner::Inner);
	const void* int_id = typeid(int);
	const void* int_ptr_id = typeid(int*);
	const void* member_ptr_id = typeid(int rtti_class_names::Owner::*);

	if (box_int_id == nullptr || box_long_id == nullptr || nested_id == nullptr) {
		return 1;
	}
	if (box_int_id == box_long_id || box_int_id == nested_id || box_long_id == nested_id) {
		return 2;
	}
	if (int_ptr_id == int_id || member_ptr_id == int_id || int_ptr_id == member_ptr_id) {
		return 3;
	}
#if defined(__ELF__)
	const char* box_zti = _ZTIN16rtti_class_names3BoxIiEE;
	const char* nested_zti = _ZTIN16rtti_class_names5Owner5InnerE;
	const void* box_zti_identity = box_zti;
	const void* nested_zti_identity = nested_zti;
	if (box_int_id != box_zti_identity || nested_id != nested_zti_identity) {
		return 4;
	}
	if (!sameText(_ZTSN16rtti_class_names3BoxIiEE, "N16rtti_class_names3BoxIiEE")) {
		return 5;
	}
	if (!sameText(_ZTSN16rtti_class_names5Owner5InnerE, "N16rtti_class_names5Owner5InnerE")) {
		return 6;
	}
#endif
	return 0;
}
