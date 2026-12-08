import { JSContext, JSValue } from '@devzeng/quickjs';
import { router } from '@kit.ArkUI';
import { TestSectionWithExpected, TestCase } from '../components/TestSection';

@Entry
@Component
struct IssueRegressionTest {
  @State issue1Cases: TestCase[] = [];
  @State issue2Cases: TestCase[] = [];
  @State issue3Cases: TestCase[] = [];
  @State issue4Cases: TestCase[] = [];

  aboutToAppear(): void {
    const context = new JSContext();

    // #1 setValue / setValueAtIndex should store the referenced JSValue.
    const objectValue = JSValue.valueWithNewObject(context);
    const arrayValue = JSValue.valueWithNewArray(context, 1);
    const number42 = JSValue.valueWithNumber(42, context);
    objectValue.setValue(number42, 'slot');
    arrayValue.setValueAtIndex(number42, 0);
    this.issue1Cases = [
      {
        name: "object.setValue(42, 'slot')",
        expected: '42',
        actual: objectValue.getProperty('slot').toNumber().toString()
      },
      {
        name: 'array.setValueAtIndex(42, 0)',
        expected: '42',
        actual: arrayValue.valueAtIndex(0).toNumber().toString()
      }
    ];

    // #2 invokeMethod should keep the receiver as `this`.
    const methodObject = context.evaluateScript(
      '({base: 7, read: function () { return this.base; }, ' +
      'add: function (a, b) { return this.base + a + b; }})');
    const readResult = methodObject.invokeMethod('read', []);
    const addResult = methodObject.invokeMethod('add', [
      JSValue.valueWithNumber(1, context),
      JSValue.valueWithNumber(2, context)
    ]);
    this.issue2Cases = [
      { name: "obj.invokeMethod('read', [])", expected: '7', actual: readResult.toNumber().toString() },
      { name: "obj.invokeMethod('add', [1, 2])", expected: '10', actual: addResult.toNumber().toString() }
    ];

    // #3 toDictionary should keep returned value handles alive.
    const dictionaryObject = context.evaluateScript("({slot: 42, name: 'Alice', active: true})");
    const dictionary = dictionaryObject.toDictionary();
    let slotActual = 'undefined';
    let nameActual = 'undefined';
    let activeActual = 'undefined';
    if (dictionary !== null) {
      slotActual = dictionary['slot']?.toNumber().toString() ?? 'undefined';
      nameActual = dictionary['name']?.toString() ?? 'undefined';
      activeActual = dictionary['active']?.toString() ?? 'undefined';
    }
    this.issue3Cases = [
      { name: "dict['slot']", expected: '42', actual: slotActual },
      { name: "dict['name']", expected: 'Alice', actual: nameActual },
      { name: "dict['active']", expected: 'true', actual: activeActual }
    ];

    // #4 Strings containing NUL should keep their full length on both paths.
    const nulString = 'a' + String.fromCharCode(0) + 'b';
    const createdString = JSValue.valueWithString(nulString, context);
    const evaluatedString = context.evaluateScript(JSON.stringify(nulString));
    this.issue4Cases = [
      {
        name: 'valueWithString length',
        expected: '3',
        actual: createdString.getProperty('length').toNumber().toString()
      },
      {
        name: 'evaluated string length',
        expected: '3',
        actual: evaluatedString.getProperty('length').toNumber().toString()
      },
      {
        name: 'valueWithString toString round-trip',
        expected: 'true',
        actual: (createdString.toString() === nulString).toString()
      },
      {
        name: 'evaluated toString round-trip',
        expected: 'true',
        actual: (evaluatedString.toString() === nulString).toString()
      }
    ];

    context.release();
  }

  build() {
    Column() {
      Row() {
        Button('← Back')
          .fontSize(16)
          .fontColor('#1a73e8')
          .backgroundColor(Color.Transparent)
          .onClick(() => {
            router.back();
          })
        Text('Issue Regression')
          .fontSize(20)
          .fontWeight(FontWeight.Bold)
          .margin({ left: 12 })
      }
      .width('100%')
      .padding({ left: 16, top: 12, bottom: 12 })

      Scroll() {
        Column({ space: 12 }) {
          TestSectionWithExpected('#1 setValue / setValueAtIndex', this.issue1Cases)
          TestSectionWithExpected('#2 invokeMethod loses this', this.issue2Cases)
          TestSectionWithExpected('#3 toDictionary releases handle early', this.issue3Cases)
          TestSectionWithExpected('#4 NUL string truncation', this.issue4Cases)
        }
        .width('100%')
        .padding(16)
      }
      .layoutWeight(1)
    }
    .width('100%')
    .height('100%')
  }
}
