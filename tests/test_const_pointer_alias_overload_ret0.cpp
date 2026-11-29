struct Record {
	short value;
};

using RecordPointer = Record*;
using ConstRecordPointer = const Record*;
using ShortPointer = short*;
using ConstShortPointer = const short*;

struct RecordTypes {
	using Pointer = Record*;
};

template <class T>
using ObjectPointer = T*;

template <class T>
struct ObjectTypes {
	using Pointer = T*;
};

static int select(Record* pointer) {
	return pointer->value;
}

static int select(const Record* pointer) {
	return pointer->value + 1;
}

static int select(short* pointer) {
	return *pointer;
}

static int select(const short* pointer) {
	return *pointer + 1;
}

static int fromMutable(RecordPointer const pointer) {
	static_assert(__is_same(decltype(pointer), Record* const));
	return select(pointer);
}

static int fromConst(ConstRecordPointer const pointer) {
	static_assert(__is_same(decltype(pointer), const Record* const));
	return select(pointer);
}

static int fromShort(const ShortPointer pointer) {
	return select(pointer);
}

static int fromConstShort(const ConstShortPointer pointer) {
	return select(pointer);
}

static int fromMember(const RecordTypes::Pointer pointer) {
	static_assert(__is_same(decltype(pointer), Record* const));
	return select(pointer);
}

static int fromAliasTemplate(const ObjectPointer<Record> pointer) {
	static_assert(__is_same(decltype(pointer), Record* const));
	return select(pointer);
}

static int fromClassTemplateMember(const ObjectTypes<Record>::Pointer pointer) {
	static_assert(__is_same(decltype(pointer), Record* const));
	return select(pointer);
}

int main() {
	Record record{7};
	if (fromMutable(&record) != 7) {
		return 1;
	}
	if (fromConst(&record) != 8) {
		return 2;
	}
	short number = 12;
	if (fromShort(&number) != 12) {
		return 3;
	}
	if (fromConstShort(&number) != 13) {
		return 4;
	}
	if (fromMember(&record) != 7) {
		return 5;
	}
	if (fromAliasTemplate(&record) != 7) {
		return 6;
	}
	if (fromClassTemplateMember(&record) != 7) {
		return 7;
	}
	return 0;
}
