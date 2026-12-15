module t08_classes_virtuals;

// Test 08: Classes, inheritance, override, virtual dispatch, super, dynamic cast, typeid
import core.stdc.stdio : printf;

class Animal {
    int legs = 4;
    this(int l) { legs = l; }
    int speak() { return 1; }
    int total() { return legs + speak(); }
}

class Dog : Animal {
    int barkVol;
    this(int v) {
        super(4);
        barkVol = v;
    }
    override int speak() { return 10 + barkVol; }
    int baseSpeak() { return super.speak(); }
}

class Cat : Animal {
    this() { super(4); }
    override int speak() { return 20; }
}

int main() {
    Animal a1 = new Dog(5);
    Animal a2 = new Cat();
    Dog d = cast(Dog)a1;
    Dog bad = cast(Dog)a2;
    Cat c = cast(Cat)a2;

    printf("virt=%d %d total=%d %d super=%d\n",
           a1.speak(), a2.speak(), a1.total(), a2.total(), d ? d.baseSpeak() : -1);
    printf("cast=%d %d %d\n", d !is null ? 1 : 0, bad is null ? 1 : 0, c !is null ? 1 : 0);
    printf("typeid=%d %d\n",
           typeid(Dog) !is null ? 1 : 0,
           typeid(Dog) !is typeid(Cat) ? 1 : 0);
    return 0;
}
