# NextDLNAPlayer
基于C++的DLNA渲染器

# 作用
该程序用于在Windows下创建DLNA客户端/渲染器，使用手机上的支持投屏的APP例如哔哩哔哩，可以正常选择设备和投射。

如果你的PC网络是公用网络，你必须设置为专用网络，才可以让设备识别到。

如果你的PC已改为专用网络，但还是搜索不到，你可以试试把所有网卡都改成专用网络，然后去services.msc重启一下NextDLNAPlayer那个服务，应该就可以使用。如果再不行那你可以尝试重启电脑。

<img width="253" height="57" alt="Snipaste_2026-12-16_09-36-17" src="https://github.com/user-attachments/assets/6636b403-506e-4cb9-96b6-b6068829008d" />
在托盘可以看到设置图标，点击即可打开设置

<img width="632" height="555" alt="Snipaste_2026-12-16_09-36-56" src="https://github.com/user-attachments/assets/4a6d0341-95d7-4821-82c2-b3f0a243a79c" />

为方便修改设置，这个设置并不能退出，即使使用taskkill将其杀死，也会被服务重新拉起

# 演示
正如设置界面所说，点击空格键是暂停/播放、方向键用于快进后退、F11可以窗口全屏、F12可以独占全屏。

<img width="946" height="861" alt="Snipaste_2026-12-15_10-16-34" src="https://github.com/user-attachments/assets/ded98a28-0b7e-4329-be68-306780375cea" />

<img width="855" height="511" alt="Snipaste_2026-12-16_10-08-07" src="https://github.com/user-attachments/assets/5a7a2ada-11a0-4fb6-95ed-75ffb11f6b0e" />

<img width="666" height="593" alt="Snipaste_2026-12-16_10-08-30" src="https://github.com/user-attachments/assets/ddd79c18-b491-41f7-8389-660ce177e6bb" />

<img width="426" height="976" alt="Snipaste_2026-12-16_10-09-00" src="https://github.com/user-attachments/assets/cc613cda-2c6d-4b9d-aac9-8b83d996a454" />

# 许可证
This project is under MIT License
