// Two translation units each declare their own `namespace { struct Widget; }`
// with member functions of the same names. The anonymous-namespace owner is a
// distinct class per translation unit, so its member symbols must be
// translation-unit local: a weak or global symbol would let one unit's
// definition satisfy the other and both readers would observe one value.
// Linux-only (`run_all_tests.ps1` excludes it) because only the ELF writer
// gives anonymous-namespace members local binding.
namespace {
struct Widget {
	int value;
	Widget();
	~Widget();
	int get() const;
};
Widget::Widget() : value(20) {}
Widget::~Widget() {}
int Widget::get() const { return value; }
}

int firstUnitWidgetValue() {
	Widget widget;
	return widget.get();
}
