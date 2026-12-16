// Deep chain of explicitly defaulted copy constructors: each level must
// inherit deletion from its subobject through the bounded worklist without
// growing native stack with logical depth. Query several levels so every
// defaulted declaration is forced to publish its own deleted state.
struct DeepCopyLeaf {
	unsigned long long wide;
	unsigned short narrow;
	DeepCopyLeaf() : wide(0), narrow(0) {}
	DeepCopyLeaf(const DeepCopyLeaf&) = delete;
};
struct DefaultedNode0 { unsigned short tag; DeepCopyLeaf next; DefaultedNode0() : tag(0), next() {} DefaultedNode0(const DefaultedNode0&) = default; };
struct DefaultedNode1 { unsigned int tag; DefaultedNode0 next; DefaultedNode1() : tag(0), next() {} DefaultedNode1(const DefaultedNode1&) = default; };
struct DefaultedNode2 { unsigned long long tag; DefaultedNode1 next; DefaultedNode2() : tag(0), next() {} DefaultedNode2(const DefaultedNode2&) = default; };
struct DefaultedNode3 { unsigned char tag; DefaultedNode2 next; DefaultedNode3() : tag(0), next() {} DefaultedNode3(const DefaultedNode3&) = default; };
struct DefaultedNode4 { unsigned short tag; DefaultedNode3 next; DefaultedNode4() : tag(0), next() {} DefaultedNode4(const DefaultedNode4&) = default; };
struct DefaultedNode5 { unsigned int tag; DefaultedNode4 next; DefaultedNode5() : tag(0), next() {} DefaultedNode5(const DefaultedNode5&) = default; };
struct DefaultedNode6 { unsigned long long tag; DefaultedNode5 next; DefaultedNode6() : tag(0), next() {} DefaultedNode6(const DefaultedNode6&) = default; };
struct DefaultedNode7 { unsigned char tag; DefaultedNode6 next; DefaultedNode7() : tag(0), next() {} DefaultedNode7(const DefaultedNode7&) = default; };
struct DefaultedNode8 { unsigned short tag; DefaultedNode7 next; DefaultedNode8() : tag(0), next() {} DefaultedNode8(const DefaultedNode8&) = default; };
struct DefaultedNode9 { unsigned int tag; DefaultedNode8 next; DefaultedNode9() : tag(0), next() {} DefaultedNode9(const DefaultedNode9&) = default; };
struct DefaultedNode10 { unsigned long long tag; DefaultedNode9 next; DefaultedNode10() : tag(0), next() {} DefaultedNode10(const DefaultedNode10&) = default; };
struct DefaultedNode11 { unsigned char tag; DefaultedNode10 next; DefaultedNode11() : tag(0), next() {} DefaultedNode11(const DefaultedNode11&) = default; };
struct DefaultedNode12 { unsigned short tag; DefaultedNode11 next; DefaultedNode12() : tag(0), next() {} DefaultedNode12(const DefaultedNode12&) = default; };
struct DefaultedNode13 { unsigned int tag; DefaultedNode12 next; DefaultedNode13() : tag(0), next() {} DefaultedNode13(const DefaultedNode13&) = default; };
struct DefaultedNode14 { unsigned long long tag; DefaultedNode13 next; DefaultedNode14() : tag(0), next() {} DefaultedNode14(const DefaultedNode14&) = default; };
struct DefaultedNode15 { unsigned char tag; DefaultedNode14 next; DefaultedNode15() : tag(0), next() {} DefaultedNode15(const DefaultedNode15&) = default; };
struct DefaultedNode16 { unsigned short tag; DefaultedNode15 next; DefaultedNode16() : tag(0), next() {} DefaultedNode16(const DefaultedNode16&) = default; };
struct DefaultedNode17 { unsigned int tag; DefaultedNode16 next; DefaultedNode17() : tag(0), next() {} DefaultedNode17(const DefaultedNode17&) = default; };
struct DefaultedNode18 { unsigned long long tag; DefaultedNode17 next; DefaultedNode18() : tag(0), next() {} DefaultedNode18(const DefaultedNode18&) = default; };
struct DefaultedNode19 { unsigned char tag; DefaultedNode18 next; DefaultedNode19() : tag(0), next() {} DefaultedNode19(const DefaultedNode19&) = default; };
struct DefaultedNode20 { unsigned short tag; DefaultedNode19 next; DefaultedNode20() : tag(0), next() {} DefaultedNode20(const DefaultedNode20&) = default; };
struct DefaultedNode21 { unsigned int tag; DefaultedNode20 next; DefaultedNode21() : tag(0), next() {} DefaultedNode21(const DefaultedNode21&) = default; };
struct DefaultedNode22 { unsigned long long tag; DefaultedNode21 next; DefaultedNode22() : tag(0), next() {} DefaultedNode22(const DefaultedNode22&) = default; };
struct DefaultedNode23 { unsigned char tag; DefaultedNode22 next; DefaultedNode23() : tag(0), next() {} DefaultedNode23(const DefaultedNode23&) = default; };
struct DefaultedNode24 { unsigned short tag; DefaultedNode23 next; DefaultedNode24() : tag(0), next() {} DefaultedNode24(const DefaultedNode24&) = default; };
struct DefaultedNode25 { unsigned int tag; DefaultedNode24 next; DefaultedNode25() : tag(0), next() {} DefaultedNode25(const DefaultedNode25&) = default; };
struct DefaultedNode26 { unsigned long long tag; DefaultedNode25 next; DefaultedNode26() : tag(0), next() {} DefaultedNode26(const DefaultedNode26&) = default; };
struct DefaultedNode27 { unsigned char tag; DefaultedNode26 next; DefaultedNode27() : tag(0), next() {} DefaultedNode27(const DefaultedNode27&) = default; };
struct DefaultedNode28 { unsigned short tag; DefaultedNode27 next; DefaultedNode28() : tag(0), next() {} DefaultedNode28(const DefaultedNode28&) = default; };
struct DefaultedNode29 { unsigned int tag; DefaultedNode28 next; DefaultedNode29() : tag(0), next() {} DefaultedNode29(const DefaultedNode29&) = default; };
struct DefaultedNode30 { unsigned long long tag; DefaultedNode29 next; DefaultedNode30() : tag(0), next() {} DefaultedNode30(const DefaultedNode30&) = default; };
struct DefaultedNode31 { unsigned char tag; DefaultedNode30 next; DefaultedNode31() : tag(0), next() {} DefaultedNode31(const DefaultedNode31&) = default; };
struct DefaultedNode32 { unsigned short tag; DefaultedNode31 next; DefaultedNode32() : tag(0), next() {} DefaultedNode32(const DefaultedNode32&) = default; };
struct DefaultedNode33 { unsigned int tag; DefaultedNode32 next; DefaultedNode33() : tag(0), next() {} DefaultedNode33(const DefaultedNode33&) = default; };
struct DefaultedNode34 { unsigned long long tag; DefaultedNode33 next; DefaultedNode34() : tag(0), next() {} DefaultedNode34(const DefaultedNode34&) = default; };
struct DefaultedNode35 { unsigned char tag; DefaultedNode34 next; DefaultedNode35() : tag(0), next() {} DefaultedNode35(const DefaultedNode35&) = default; };
struct DefaultedNode36 { unsigned short tag; DefaultedNode35 next; DefaultedNode36() : tag(0), next() {} DefaultedNode36(const DefaultedNode36&) = default; };
struct DefaultedNode37 { unsigned int tag; DefaultedNode36 next; DefaultedNode37() : tag(0), next() {} DefaultedNode37(const DefaultedNode37&) = default; };
struct DefaultedNode38 { unsigned long long tag; DefaultedNode37 next; DefaultedNode38() : tag(0), next() {} DefaultedNode38(const DefaultedNode38&) = default; };
struct DefaultedNode39 { unsigned char tag; DefaultedNode38 next; DefaultedNode39() : tag(0), next() {} DefaultedNode39(const DefaultedNode39&) = default; };

int main() {
	const bool deleted0 = !__is_constructible(DefaultedNode0, const DefaultedNode0&);
	const bool deleted1 = !__is_constructible(DefaultedNode1, const DefaultedNode1&);
	const bool deleted4 = !__is_constructible(DefaultedNode4, const DefaultedNode4&);
	const bool deleted9 = !__is_constructible(DefaultedNode9, const DefaultedNode9&);
	const bool deleted19 = !__is_constructible(DefaultedNode19, const DefaultedNode19&);
	const bool deleted29 = !__is_constructible(DefaultedNode29, const DefaultedNode29&);
	const bool deleted39 = !__is_constructible(DefaultedNode39, const DefaultedNode39&);
	return deleted0 && deleted1 && deleted4 && deleted9 && deleted19 && deleted29 && deleted39 ? 42 : 0;
}
