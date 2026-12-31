import assert from 'node:assert/strict'
import { test } from 'node:test'
import { language, resolveLanguage, setLanguage, subscribe, t, tf } from './i18n.core.ts'

test('automatic language follows the browser locale and explicit choices override it', () => {
  const original = Object.getOwnPropertyDescriptor(globalThis, 'navigator')
  Object.defineProperty(globalThis, 'navigator', { configurable: true, value: { language: 'zh-Hant' } })
  try {
    assert.equal(resolveLanguage('auto'), 'zh-CN')
    assert.equal(resolveLanguage(undefined), 'zh-CN')
    assert.equal(resolveLanguage('en'), 'en')
    assert.equal(resolveLanguage('zh-CN'), 'zh-CN')
  } finally {
    if (original) Object.defineProperty(globalThis, 'navigator', original)
    else Reflect.deleteProperty(globalThis, 'navigator')
  }
})

test('language changes notify listeners and update translated text', () => {
  const original = language()
  let notifications = 0
  const unsubscribe = subscribe(() => notifications++)
  try {
    assert.equal(setLanguage('zh-CN'), original !== 'zh-CN')
    assert.equal(t('Save'), '保存')
    assert.equal(t('constructor'), 'constructor')
    assert.equal(t('Keep HDR'), '保留 HDR')
    assert.equal(tf('Volume of {0}', { 0: '游戏 $&' }), '游戏 $& 的音量')
    assert.equal(setLanguage('zh-CN'), false)
    assert.equal(setLanguage('en'), true)
    assert.equal(t('Save'), 'Save')
    assert.equal(notifications, original === 'zh-CN' ? 1 : 2)
  } finally {
    unsubscribe()
    setLanguage(original)
  }
})
