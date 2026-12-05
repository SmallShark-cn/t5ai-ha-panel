' HA Panel PC agent launcher (started at logon)
Set sh = CreateObject("WScript.Shell")
sh.Run """C:\Program Files\Python311\pythonw.exe"" ""D:\Tuya\pc_agent\ha_pc_agent.py""", 0, False
