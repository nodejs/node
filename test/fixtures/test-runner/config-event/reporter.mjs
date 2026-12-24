// Reports the received events as a single JSON object.
export default async function* reporter(source) {
  const types = [];
  const configs = [];
  const passed = [];
  for await (const { type, data } of source) {
    types.push(type);
    if (type === 'test:config') {
      configs.push(data);
    } else if (type === 'test:pass') {
      passed.push(data.name);
    }
  }
  yield JSON.stringify({ types, configs, passed });
}
