// Prints the events needed to check where test:log is emitted, one per line.
export default async function* reporter(source) {
  for await (const { type, data } of source) {
    if (type === 'test:enqueue' || type === 'test:log') {
      const { name, testId, message, data: payload } = data;
      yield `${JSON.stringify({ type, name, testId, message, data: payload })}\n`;
    }
  }
}
