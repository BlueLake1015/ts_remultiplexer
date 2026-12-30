/* The web panel in a real browser. Usage: node ui.mjs URL PASSWORD [directory for pictures]
 * Needs playwright-core (NODE_PATH or PLAYWRIGHT pointing at it) and its Chromium, or CHROMIUM naming another one. */
import { createRequire } from 'module';
const { chromium } = createRequire(import.meta.url)(process.env.PLAYWRIGHT || 'playwright-core');
const [url, password, shots] = process.argv.slice(2);
const b = await chromium.launch(process.env.CHROMIUM ? { executablePath: process.env.CHROMIUM } : {}), problems = [];
const ctx = await b.newContext({ viewport: { width: 1360, height: 900 }, colorScheme: process.env.SCHEME || 'light' });
const p = await ctx.newPage();
p.setDefaultTimeout(8000);
p.on('pageerror', e => problems.push('exception: ' + e.message));
p.on('console', m => { if (m.type() === 'error' && !/40[0139]/.test(m.text())) problems.push('console: ' + m.text()); });
const shot = async n => { if (shots) await p.screenshot({ path: `${shots}/${n}.png` }); };
const must = (c, t) => { if (!c) problems.push(t); };
const see = async t => { try { await p.getByText(t).first().waitFor({ timeout: 8000 }); } catch { problems.push('not seen: ' + t); await shot('missing-' + problems.length); } };
const nav = async t => { await p.locator('nav').getByRole('link', { name: t, exact: true }).click(); await p.waitForTimeout(500); };

await p.goto(url);
await p.fill('#p', 'wrong-password');
await p.getByRole('button', { name: 'Log in' }).click();
await see('wrong user name or password');
await p.fill('#p', password);
await p.getByRole('button', { name: 'Log in' }).click();
await see('Inputs receiving');

/* an input */
await nav('Inputs');
await p.getByRole('button', { name: 'Add input' }).click();
await p.getByLabel('Name', { exact: true }).fill('Headend <b>A</b>');
await p.getByLabel('Address', { exact: true }).fill(process.env.SRC1);
await p.getByLabel('Address', { exact: true }).press('Tab');
await p.getByRole('button', { name: 'Add a backup source' }).click();
await see('Redundancy');
await p.getByLabel('Address', { exact: true }).nth(1).fill('nonsense');
await p.getByRole('button', { name: 'Save' }).click();
await see('sources[1].url');
await p.getByLabel('Address', { exact: true }).nth(1).fill(process.env.SRC2);
await p.getByRole('button', { name: 'Save' }).click();
await see('Bit rate, last three minutes');
await see('Multi One');
await shot('input');
must(await p.locator('h1 b').count() === 0, 'markup from a name was interpreted');
await p.getByRole('tab', { name: 'PIDs' }).click(); await see('Null packets'); await shot('input-pids');
await p.getByRole('tab', { name: 'TR 101 290' }).click(); await see('TS sync loss'); await shot('input-tr');
await p.getByRole('tab', { name: 'Tables' }).click(); await see(/PAT {2}PID 0/); await p.locator('.tree > details > summary').nth(1).click(); await shot('input-tables');

/* an output */
await nav('Outputs');
await p.getByRole('button', { name: 'Add output' }).click();
await p.getByLabel('Name', { exact: true }).first().fill('Mux One');
await p.getByRole('button', { name: 'Add Multi One' }).click();
await p.getByRole('button', { name: /Add Multi Zwei/ }).click();
await p.getByLabel('Channel number (LCN)').first().fill('12');
await p.getByText('Streams and PIDs').first().click();
await see('MPEG-2 video');
await p.getByPlaceholder('Automatic', { exact: true }).first().fill('0x200, 513');
await p.getByText('Scrambling', { exact: true }).nth(1).click();
await p.getByLabel('Method').nth(1).selectOption('biss1');
await p.getByLabel('Key (even)').fill('112233445566');
await p.getByLabel('Address', { exact: true }).fill(process.env.DST);
await p.getByLabel('Address', { exact: true }).press('Tab');
await shot('output-edit');
await p.getByRole('button', { name: 'Save' }).click();
await see('Destinations');
await see('Sending');
await p.waitForTimeout(3500);
await shot('output');
await p.getByRole('button', { name: 'Edit' }).click();
await see('Edit Mux One');
must((await p.getByLabel('Key (even)').inputValue()).startsWith('********'), 'the key is shown');
must(await p.getByLabel('Channel number (LCN)').first().inputValue() === '12', 'the channel number is lost');
await p.getByRole('button', { name: 'Cancel' }).click();

await nav('Routing'); await see('Services of the inputs'); await shot('routing');
const before = await p.locator('.matrix input:checked').count();
await p.locator('.matrix input:not(:checked)').first().click(); await see(/added to Mux One/);
await p.waitForTimeout(1500);
must(await p.locator('.matrix input:checked').count() === before + 1, 'the routing did not change');
await nav('Programme guide'); await see('Channels');
await p.getByRole('button', { name: 'New channel' }).click();
await p.getByLabel('Identifier').fill('one.tv'); await p.getByLabel('Name', { exact: true }).fill('One');
await p.getByRole('button', { name: 'Create' }).click(); await see('Add an event'); await shot('guide');
await nav('Events'); await see(/output added/); await shot('events');
await nav('System'); await see('My password');
await p.getByLabel('New user').fill('guest'); await p.getByLabel('Password', { exact: true }).fill('guest-pass-1'); await p.getByRole('button', { name: 'Add user' }).click(); await see('guest'); await shot('system');
await nav('Overview'); await p.waitForTimeout(2500); await shot('overview');
await p.setViewportSize({ width: 420, height: 800 }); await p.waitForTimeout(600); await shot('overview-narrow');
must(await p.evaluate(() => document.documentElement.scrollWidth <= innerWidth), 'the page is wider than a narrow window');
await p.setViewportSize({ width: 1360, height: 900 });

/* a user that may only look */
await p.getByRole('button', { name: 'Log out' }).click();
await p.fill('#u', 'guest'); await p.fill('#p', 'guest-pass-1'); await p.getByRole('button', { name: 'Log in' }).click();
await see('Inputs receiving');
await nav('Outputs'); must(await p.getByRole('button', { name: 'Add output' }).count() === 0, 'a viewer may add outputs');
await b.close();
console.log(problems.length ? problems.join('\n') : 'web panel: ok');
process.exit(problems.length ? 1 : 0);
