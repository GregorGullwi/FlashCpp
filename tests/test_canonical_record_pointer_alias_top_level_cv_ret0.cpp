struct Record {
	int value;
};

using RecordPointer = Record*;
using ConstRecordPointer = const Record*;

static int readMutable(Record* pointer) {
	return pointer->value;
}

static int readConst(const Record* pointer) {
	return pointer->value;
}

static int fromMutable(RecordPointer const pointer) {
	return readMutable(pointer);
}

static int fromConst(ConstRecordPointer const pointer) {
	return readConst(pointer);
}

int main() {
	Record record{7};
	return fromMutable(&record) == 7 && fromConst(&record) == 7 ? 0 : 1;
}
