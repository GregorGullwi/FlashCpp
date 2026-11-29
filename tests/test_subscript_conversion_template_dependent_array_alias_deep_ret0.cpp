// A 96-level alias-template forwarding chain keeps the dependent array-reference
// return shape of a built-in subscript conversion template.
template<class T>
using ArrayRef0 = T (&)[3];

template<class T>
using ArrayRef1 = ArrayRef0<T>;

template<class T>
using ArrayRef2 = ArrayRef1<T>;

template<class T>
using ArrayRef3 = ArrayRef2<T>;

template<class T>
using ArrayRef4 = ArrayRef3<T>;

template<class T>
using ArrayRef5 = ArrayRef4<T>;

template<class T>
using ArrayRef6 = ArrayRef5<T>;

template<class T>
using ArrayRef7 = ArrayRef6<T>;

template<class T>
using ArrayRef8 = ArrayRef7<T>;

template<class T>
using ArrayRef9 = ArrayRef8<T>;

template<class T>
using ArrayRef10 = ArrayRef9<T>;

template<class T>
using ArrayRef11 = ArrayRef10<T>;

template<class T>
using ArrayRef12 = ArrayRef11<T>;

template<class T>
using ArrayRef13 = ArrayRef12<T>;

template<class T>
using ArrayRef14 = ArrayRef13<T>;

template<class T>
using ArrayRef15 = ArrayRef14<T>;

template<class T>
using ArrayRef16 = ArrayRef15<T>;

template<class T>
using ArrayRef17 = ArrayRef16<T>;

template<class T>
using ArrayRef18 = ArrayRef17<T>;

template<class T>
using ArrayRef19 = ArrayRef18<T>;

template<class T>
using ArrayRef20 = ArrayRef19<T>;

template<class T>
using ArrayRef21 = ArrayRef20<T>;

template<class T>
using ArrayRef22 = ArrayRef21<T>;

template<class T>
using ArrayRef23 = ArrayRef22<T>;

template<class T>
using ArrayRef24 = ArrayRef23<T>;

template<class T>
using ArrayRef25 = ArrayRef24<T>;

template<class T>
using ArrayRef26 = ArrayRef25<T>;

template<class T>
using ArrayRef27 = ArrayRef26<T>;

template<class T>
using ArrayRef28 = ArrayRef27<T>;

template<class T>
using ArrayRef29 = ArrayRef28<T>;

template<class T>
using ArrayRef30 = ArrayRef29<T>;

template<class T>
using ArrayRef31 = ArrayRef30<T>;

template<class T>
using ArrayRef32 = ArrayRef31<T>;

template<class T>
using ArrayRef33 = ArrayRef32<T>;

template<class T>
using ArrayRef34 = ArrayRef33<T>;

template<class T>
using ArrayRef35 = ArrayRef34<T>;

template<class T>
using ArrayRef36 = ArrayRef35<T>;

template<class T>
using ArrayRef37 = ArrayRef36<T>;

template<class T>
using ArrayRef38 = ArrayRef37<T>;

template<class T>
using ArrayRef39 = ArrayRef38<T>;

template<class T>
using ArrayRef40 = ArrayRef39<T>;

template<class T>
using ArrayRef41 = ArrayRef40<T>;

template<class T>
using ArrayRef42 = ArrayRef41<T>;

template<class T>
using ArrayRef43 = ArrayRef42<T>;

template<class T>
using ArrayRef44 = ArrayRef43<T>;

template<class T>
using ArrayRef45 = ArrayRef44<T>;

template<class T>
using ArrayRef46 = ArrayRef45<T>;

template<class T>
using ArrayRef47 = ArrayRef46<T>;

template<class T>
using ArrayRef48 = ArrayRef47<T>;

template<class T>
using ArrayRef49 = ArrayRef48<T>;

template<class T>
using ArrayRef50 = ArrayRef49<T>;

template<class T>
using ArrayRef51 = ArrayRef50<T>;

template<class T>
using ArrayRef52 = ArrayRef51<T>;

template<class T>
using ArrayRef53 = ArrayRef52<T>;

template<class T>
using ArrayRef54 = ArrayRef53<T>;

template<class T>
using ArrayRef55 = ArrayRef54<T>;

template<class T>
using ArrayRef56 = ArrayRef55<T>;

template<class T>
using ArrayRef57 = ArrayRef56<T>;

template<class T>
using ArrayRef58 = ArrayRef57<T>;

template<class T>
using ArrayRef59 = ArrayRef58<T>;

template<class T>
using ArrayRef60 = ArrayRef59<T>;

template<class T>
using ArrayRef61 = ArrayRef60<T>;

template<class T>
using ArrayRef62 = ArrayRef61<T>;

template<class T>
using ArrayRef63 = ArrayRef62<T>;

template<class T>
using ArrayRef64 = ArrayRef63<T>;

template<class T>
using ArrayRef65 = ArrayRef64<T>;

template<class T>
using ArrayRef66 = ArrayRef65<T>;

template<class T>
using ArrayRef67 = ArrayRef66<T>;

template<class T>
using ArrayRef68 = ArrayRef67<T>;

template<class T>
using ArrayRef69 = ArrayRef68<T>;

template<class T>
using ArrayRef70 = ArrayRef69<T>;

template<class T>
using ArrayRef71 = ArrayRef70<T>;

template<class T>
using ArrayRef72 = ArrayRef71<T>;

template<class T>
using ArrayRef73 = ArrayRef72<T>;

template<class T>
using ArrayRef74 = ArrayRef73<T>;

template<class T>
using ArrayRef75 = ArrayRef74<T>;

template<class T>
using ArrayRef76 = ArrayRef75<T>;

template<class T>
using ArrayRef77 = ArrayRef76<T>;

template<class T>
using ArrayRef78 = ArrayRef77<T>;

template<class T>
using ArrayRef79 = ArrayRef78<T>;

template<class T>
using ArrayRef80 = ArrayRef79<T>;

template<class T>
using ArrayRef81 = ArrayRef80<T>;

template<class T>
using ArrayRef82 = ArrayRef81<T>;

template<class T>
using ArrayRef83 = ArrayRef82<T>;

template<class T>
using ArrayRef84 = ArrayRef83<T>;

template<class T>
using ArrayRef85 = ArrayRef84<T>;

template<class T>
using ArrayRef86 = ArrayRef85<T>;

template<class T>
using ArrayRef87 = ArrayRef86<T>;

template<class T>
using ArrayRef88 = ArrayRef87<T>;

template<class T>
using ArrayRef89 = ArrayRef88<T>;

template<class T>
using ArrayRef90 = ArrayRef89<T>;

template<class T>
using ArrayRef91 = ArrayRef90<T>;

template<class T>
using ArrayRef92 = ArrayRef91<T>;

template<class T>
using ArrayRef93 = ArrayRef92<T>;

template<class T>
using ArrayRef94 = ArrayRef93<T>;

template<class T>
using ArrayRef95 = ArrayRef94<T>;

template<class T>
struct DeepSource {
	T data[3];

	template<class U = void>
	operator ArrayRef95<T>() { return data; }
};

int main() {
	DeepSource<int> source;
	source.data[1] = 42;
	return source[1] == 42 ? 0 : 1;
}
